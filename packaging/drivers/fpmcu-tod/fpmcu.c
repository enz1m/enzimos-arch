// SPDX-License-Identifier: LGPL-2.1-or-later
#include "drivers_api.h"
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <string.h>

#define STATE "/var/lib/fprint-fpmcu/"
#define TEMPLATE_SIZE 86080
#define CHUNK 480
#define STAGES 10
#define BUSY 16
#define EMPTY 9
#define MODE 0x402
#define INFO 0x403
#define FRAME 0x404
#define TEMPLATE 0x405
#define CONTEXT 0x406
#define SEED 0x408
#define ENC_STATUS 0x409
#define SECRET 0x40a
#define FINGER_UP 4
#define ENROLL 16
#define IMAGE 32
#define MATCH 64
#define EVENT_UP (1u << 30)
#define EVENT_ENROLL (1u << 27)
#define EVENT_MATCH (1u << 28)

typedef struct
{
  FpDevice parent;
} Fpmcu;
typedef struct
{
  FpDeviceClass parent;
} FpmcuClass;
G_DEFINE_TYPE (Fpmcu, fpi_tod_shared_driver, FP_TYPE_DEVICE)

typedef struct
{
  GUsbDevice *usb;
  FpPrint *print;
  gboolean enrolling, matched, finished;
  guint8 context[32], record[TEMPLATE_SIZE + 32];
  GError *error;
} Operation;

static guint32
word (const guint8 *p)
{
  guint32 v;
  memcpy (&v, p, 4);
  return GUINT32_FROM_LE (v);
}

static guint8
sum (const guint8 *p, gsize len)
{
  guint8 n = 0;
  while (len--)
    n += *p++;
  return n;
}

static int
command (Operation *op, guint16 id, guint8 version, const void *payload,
         gsize len, void *out, gsize min, gsize max)
{
  guint8 tx[528]
      = { 3, 0, id & 255, id >> 8, version, 0, len & 255, len >> 8 },
      rx[576];
  gsize n = 0;
  if (len > sizeof tx - 8)
    return -1;
  if (len)
    memcpy (tx + 8, payload, len);
  tx[1] = -sum (tx, len + 8);
  gboolean ok = g_usb_device_bulk_transfer (op->usb, 1, tx, len + 8, &n, 1500,
                                            NULL, &op->error);
  OPENSSL_cleanse (tx, sizeof tx);
  if (!ok || n != len + 8)
    return -1;
  // The controller queues a response-ready notification for every command.
  // Leaving the interrupt endpoint unread eventually stalls both bulk pipes.
  for (int i = 0; i < 16; i++)
    {
      guint8 irq[4];
      if (!g_usb_device_interrupt_transfer (op->usb, 0x82, irq, 4, &n, 2000,
                                            NULL, &op->error)
          || n != 4)
        return -1;
      if (word (irq) & 1)
        break;
      if (i == 15)
        return -1;
    }
  if (!g_usb_device_bulk_transfer (op->usb, 0x81, rx, sizeof rx, &n, 2000,
                                   NULL, &op->error))
    return -1;
  int rc = -1;
  if (n >= 8 && rx[0] == 3 && !rx[3] && !rx[6] && !rx[7]
      && (word (rx + 4) == n - 8) && !sum (rx, n))
    {
      if (rx[2])
        rc = rx[2];
      else if (n - 8 >= min && n - 8 <= max)
        {
          if (id == 0x67 && n > 8 && (rx[8] & 127) == 5 && n != 13)
            return -1;
          if (out)
            memcpy (out, rx + 8, n - 8);
          rc = 0;
        }
    }
  OPENSSL_cleanse (rx, sizeof rx);
  return rc;
}

static int
mode (Operation *op, guint32 value, guint32 *result)
{
  guint32 request = GUINT32_TO_LE (value), reply;
  int rc = command (op, MODE, 0, &request, 4, &reply, 4, 4);
  if (!rc && result)
    *result = GUINT32_FROM_LE (reply);
  return rc;
}

static gboolean
idle (Operation *op, guint32 *seeded)
{
  guint8 info[512], enc[8];
  guint32 current;
  return !mode (op, 1u << 31, &current) && !current
         && !command (op, INFO, 3, NULL, 0, info, 36, sizeof info)
         && word (info) == 0x20205446 && word (info + 8) == 0x9849
         && word (info + 20) == TEMPLATE_SIZE && word (info + 24) == 3
         && !word (info + 28) && word (info + 32) == 4
         && !command (op, ENC_STATUS, 0, NULL, 0, enc, 8, 8) && word (enc) == 1
         && (*seeded = word (enc + 4)) <= 1;
}

static gboolean
prepare_seed (Operation *op, guint32 seeded)
{
  g_autofree char *boot = NULL;
  g_autofree char *marker = NULL;
  if (!g_file_get_contents ("/proc/sys/kernel/random/boot_id", &boot, NULL,
                            &op->error))
    return FALSE;
  if (seeded)
    return g_file_get_contents (STATE "boot", &marker, NULL, &op->error)
           && !strcmp (boot, marker);

  guint8 request[36] = { 4 };
  char *file = NULL;
  gsize size = 0;
  gboolean ok = FALSE;
  if (g_file_get_contents (STATE "seed", &file, &size, &op->error))
    {
      if (size == 32)
        memcpy (request + 4, file, 32);
      OPENSSL_cleanse (file, size);
      g_free (file);
      if (size != 32)
        goto done;
    }
  else
    {
      if (!g_error_matches (op->error, G_FILE_ERROR, G_FILE_ERROR_NOENT)
          || !op->enrolling)
        goto done;
      g_clear_error (&op->error);
      if (RAND_priv_bytes (request + 4, 32) != 1
          || !g_file_set_contents_full (STATE "seed", (char *)request + 4, 32,
                                        G_FILE_SET_CONTENTS_CONSISTENT
                                            | G_FILE_SET_CONTENTS_DURABLE,
                                        0600, &op->error))
        goto done;
    }
  ok = !command (op, SEED, 0, request, sizeof request, NULL, 0, 0)
       && g_file_set_contents_full (STATE "boot", boot, -1,
                                    G_FILE_SET_CONTENTS_CONSISTENT, 0600,
                                    &op->error);
done:
  OPENSSL_cleanse (request, sizeof request);
  return ok;
}

static gboolean
context (Operation *op, const guint8 *id)
{
  guint8 p[36] = { 0 };
  if (command (op, CONTEXT, 1, p, sizeof p, NULL, 0, 0))
    return FALSE;
  p[0] = 1;
  if (id)
    memcpy (p + 4, id, 32);
  for (int i = 0; i < 60; i++)
    {
      g_usleep (25000);
      int rc = command (op, CONTEXT, 1, p, sizeof p, NULL, 0, 0);
      if (rc != BUSY)
        return !rc;
    }
  return FALSE;
}

static gboolean
transfer_template (Operation *op, GCancellable *cancel)
{
  for (guint off = 0; off < TEMPLATE_SIZE;)
    {
      if (g_cancellable_set_error_if_cancelled (cancel, &op->error))
        return FALSE;
      guint len = MIN (CHUNK, TEMPLATE_SIZE - off);
      guint32 buf[2 + CHUNK / 4];
      if (op->enrolling)
        {
          // The high nibble selects slot zero. Index zero would request an
          // image.
          buf[0] = GUINT32_TO_LE ((1u << 28) | off);
          buf[1] = GUINT32_TO_LE (len);
          if (command (op, FRAME, 0, buf, 8, op->record + off, len, len))
            return FALSE;
        }
      else
        {
          buf[0] = GUINT32_TO_LE (off);
          buf[1] = GUINT32_TO_LE (
              len | (off + len == TEMPLATE_SIZE ? 1u << 31 : 0));
          memcpy (buf + 2, op->record + off, len);
          if (command (op, TEMPLATE, 0, buf, 8 + len, NULL, 0, 0))
            return FALSE;
        }
      off += len;
    }
  return word (op->record) == 4;
}

static gboolean
proof (Operation *op)
{
  guint8 secret[32], tag[32];
  guint16 slot = 0;
  if (command (op, SECRET, 0, &slot, 2, secret, 32, 32))
    return FALSE;
  g_autoptr (GHmac) mac = g_hmac_new (G_CHECKSUM_SHA256, secret, 32);
  OPENSSL_cleanse (secret, 32);
  g_hmac_update (mac, op->context, 32);
  g_hmac_update (mac, op->record, TEMPLATE_SIZE);
  gsize size = 32;
  g_hmac_get_digest (mac, tag, &size);
  guint8 *stored = op->record + TEMPLATE_SIZE;
  if (op->enrolling)
    memcpy (stored, tag, 32);
  return CRYPTO_memcmp (stored, tag, 32) == 0;
}

static gboolean
event (Operation *op, GCancellable *cancel, guint32 mask, guint32 *value,
       gboolean partial)
{
  gint64 deadline = g_get_monotonic_time ()
                    + (partial ? 1500 : 32000) * G_TIME_SPAN_MILLISECOND;
  while (g_get_monotonic_time () < deadline)
    {
      if (g_cancellable_set_error_if_cancelled (cancel, &op->error))
        return FALSE;
      guint8 data[512] = { 0 };
      int rc = command (op, 0x67, 0, NULL, 0, data, 1, sizeof data);
      if (rc == EMPTY)
        {
          g_usleep (40000);
          continue;
        }
      if (rc)
        return FALSE;
      if ((data[0] & 127) == 5)
        {
          // A fingerprint event consists of the MKBP type and one
          // little-endian word.
          *value = word (data + 1);
          if (*value & mask)
            return TRUE;
        }
    }
  if (partial)
    op->error = fpi_device_retry_new (FP_DEVICE_RETRY_CENTER_FINGER);
  return FALSE;
}

typedef struct
{
  GTask *task;
  int stage;
  int quality;
} Progress;
static gboolean
progress (gpointer arg)
{
  Progress *p = arg;
  Operation *op = g_task_get_task_data (p->task);
  if (!op->finished)
    fpi_device_enroll_progress (
        g_task_get_source_object (p->task), p->stage, NULL,
        p->quality ? fpi_device_retry_new (
                         p->quality == 3   ? FP_DEVICE_RETRY_CENTER_FINGER
                         : p->quality == 2 ? FP_DEVICE_RETRY_REMOVE_FINGER
                                           : FP_DEVICE_RETRY_GENERAL)
                   : NULL);
  g_object_unref (p->task);
  g_free (p);
  return G_SOURCE_REMOVE;
}

static gboolean
scan (GTask *task, Operation *op, GCancellable *cancel)
{
  guint32 e;
  if (!op->enrolling)
    {
      if (!transfer_template (op, cancel))
        return FALSE;
      // Only a partial capture may be retried without consuming a PAM attempt.
      for (int attempt = 0;; attempt++)
        {
          if (g_cancellable_set_error_if_cancelled (cancel, &op->error)
              || mode (op, MATCH, NULL)
              || !event (op, cancel, EVENT_MATCH, &e, attempt != 0))
            return FALSE;
          if ((e & 15) != 4 || attempt == 2)
            break;
        }
      if (!(e & 15))
        return TRUE;
      if ((e & 15) == 2 || (e & 15) == 4)
        {
          op->error = fpi_device_retry_new ((e & 15) == 4
                                                ? FP_DEVICE_RETRY_CENTER_FINGER
                                                : FP_DEVICE_RETRY_GENERAL);
          return FALSE;
        }
      if ((e & 0xf000) || ((e & 15) != 1 && (e & 15) != 3 && (e & 15) != 5))
        return FALSE;
      op->matched = proof (op);
      return op->matched;
    }
  int stage = 0;
  for (int i = 0; i < 60; i++)
    {
      if (mode (op, ENROLL | IMAGE, NULL)
          || !event (op, cancel, EVENT_ENROLL, &e, FALSE))
        return FALSE;
      int percent = (e >> 4) & 255;
      if ((e & 15) > 3 || percent > 100)
        return FALSE;
      if (percent == 100)
        return !(e & 15) && transfer_template (op, cancel) && proof (op);
      if (mode (op, ENROLL | FINGER_UP, NULL))
        return FALSE;
      // fprintd counts progress signals, even when the reported stage repeats.
      int quality = e & 15;
      int next = MIN (STAGES - 1, (percent * STAGES + 99) / 100);
      if (!quality && next <= stage)
        quality = 2;
      if (!quality)
        stage = next;
      Progress *p = g_new0 (Progress, 1);
      *p = (Progress){ g_object_ref (task), stage, quality };
      g_main_context_invoke (g_task_get_context (task), progress, p);
      if (!event (op, cancel, EVENT_UP, &e, FALSE))
        return FALSE;
    }
  return FALSE;
}

static void
worker (GTask *task, gpointer device, gpointer data, GCancellable *cancel)
{
  Operation *op = data;
  guint32 seeded;
  guint8 protocol[12];
  gboolean ok = FALSE;
  int rc = command (op, 11, 0, NULL, 0, protocol, 12, 12);
  if (rc
      && g_error_matches (op->error, G_USB_DEVICE_ERROR,
                          G_USB_DEVICE_ERROR_TIMED_OUT))
    {
      g_clear_error (&op->error);
      rc = command (op, 11, 0, NULL, 0, protocol, 12, 12);
    }
  if (!rc && (word (protocol) & 8) && idle (op, &seeded)
      && !g_cancellable_set_error_if_cancelled (cancel, &op->error)
      && prepare_seed (op, seeded))
    {
      ok = context (op, op->context) && scan (task, op, cancel);
      GError *saved = g_steal_pointer (&op->error);
      gboolean cleared
          = !mode (op, 0, NULL) && context (op, NULL) && idle (op, &seeded);
      if (saved)
        {
          g_clear_error (&op->error);
          op->error = saved;
        }
      ok = ok && cleared;
    }
  if (ok)
    g_task_return_boolean (task, TRUE);
  else
    g_task_return_error (
        task, op->error ? g_steal_pointer (&op->error)
                        : fpi_device_error_new (FP_DEVICE_ERROR_PROTO));
}

static void
complete (GObject *source, GAsyncResult *res, gpointer unused)
{
  FpDevice *device = FP_DEVICE (source);
  Operation *op = g_task_get_task_data (G_TASK (res));
  GError *error = NULL;
  op->finished = TRUE;
  if (!g_task_propagate_boolean (G_TASK (res), &error))
    {
      if (!op->enrolling && error->domain == FP_DEVICE_RETRY)
        {
          fpi_device_verify_report (device, FPI_MATCH_ERROR, NULL, error);
          fpi_device_verify_complete (device, NULL);
        }
      else
        fpi_device_action_error (device, error);
      return;
    }
  if (op->enrolling)
    {
      g_object_set (op->print, "fpi-type", FPI_PRINT_RAW, NULL);
      g_object_set (op->print, "fpi-data",
                    g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, op->record,
                                               sizeof op->record, 1),
                    NULL);
      fpi_device_enroll_complete (device, g_object_ref (op->print), NULL);
    }
  else
    {
      fpi_device_verify_report (
          device, op->matched ? FPI_MATCH_SUCCESS : FPI_MATCH_FAIL, NULL,
          NULL);
      fpi_device_verify_complete (device, NULL);
    }
}

static void
start (FpDevice *device, gboolean enrolling)
{
  g_autoptr (GTask) task = g_task_new (
      device, fpi_device_get_cancellable (device), complete, NULL);
  Operation *op = g_new0 (Operation, 1);
  g_autoptr (GChecksum) hash = NULL;
  g_task_set_task_data (task, op, g_free);
  op->usb = fpi_device_get_usb_device (device);
  op->enrolling = enrolling;
  if (enrolling)
    fpi_device_get_enroll_data (device, &op->print);
  else
    {
      fpi_device_get_verify_data (device, &op->print);
      g_autoptr (GVariant) v = NULL;
      g_object_get (op->print, "fpi-data", &v, NULL);
      if (!v || !g_variant_is_of_type (v, G_VARIANT_TYPE_BYTESTRING)
          || g_variant_get_size (v) != sizeof op->record
          || word (g_variant_get_data (v)) != 4)
        goto invalid;
      memcpy (op->record, g_variant_get_data (v), sizeof op->record);
    }
  const char *user = fp_print_get_username (op->print);
  if (!user || !*user)
    goto invalid;
  hash = g_checksum_new (G_CHECKSUM_SHA256);
  g_checksum_update (hash, (const guint8 *)user, strlen (user));
  gsize size = 32;
  g_checksum_get_digest (hash, op->context, &size);
  g_task_run_in_thread (task, worker);
  return;
invalid:
  g_task_return_error (task,
                       fpi_device_error_new (FP_DEVICE_ERROR_DATA_INVALID));
}

static void
enroll (FpDevice *d)
{
  start (d, TRUE);
}
static void
verify (FpDevice *d)
{
  start (d, FALSE);
}
static void
open_reader (FpDevice *d)
{
  GError *error = NULL;
  g_usb_device_claim_interface (fpi_device_get_usb_device (d), 0, 0, &error);
  fpi_device_open_complete (d, error);
}
static void
close_reader (FpDevice *d)
{
  GError *error = NULL;
  g_usb_device_release_interface (fpi_device_get_usb_device (d), 0, 0, &error);
  fpi_device_close_complete (d, error);
}
static void
fpi_tod_shared_driver_init (Fpmcu *self)
{
}
static void
fpi_tod_shared_driver_class_init (FpmcuClass *klass)
{
  static const FpIdEntry ids[]
      = { { .vid = 0x18d1, .pid = 0x5403 }, { .vid = 0, .pid = 0 } };
  FpDeviceClass *c = FP_DEVICE_CLASS (klass);
  c->id = "google_fpmcu";
  c->full_name = "Google FPMCU";
  c->type = FP_DEVICE_TYPE_USB;
  c->id_table = ids;
  c->scan_type = FP_SCAN_TYPE_PRESS;
  c->features = FP_DEVICE_FEATURE_VERIFY;
  c->nr_enroll_stages = STAGES;
  c->open = open_reader;
  c->close = close_reader;
  c->enroll = enroll;
  c->verify = verify;
}
