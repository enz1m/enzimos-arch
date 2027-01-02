// SPDX-License-Identifier: LGPL-2.1-or-later
#include "drivers_api.h"
#include "reader.h"
#include <glib/gstdio.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <string.h>

#ifndef STATE
#define STATE "/var/lib/fprint-fpmcu/"
#endif
#define TEMPLATE_SIZE 86080
#define UPLOAD_CHUNK (528 - 8 - 8)
#define LEGACY_CHUNK 480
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
#define EVENT_DOWN (1u << 29)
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
  gboolean enrolling, matched, reported, finished;
  guint8 context[32], record[TEMPLATE_SIZE + 32];
  GCancellable *cancel;
  gint64 deadline;
  gboolean opening, closing;
  guint8 epoch[65];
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

static gint64
until (gint64 outer, guint ms)
{
  gint64 end = g_get_monotonic_time () + ms * G_TIME_SPAN_MILLISECOND;
  return outer ? MIN (outer, end) : end;
}

static guint
remaining (Operation *op, gint64 end)
{
  if (op->error
      || g_cancellable_set_error_if_cancelled (op->cancel, &op->error))
    return 0;
  gint64 us = end - g_get_monotonic_time ();
  if (us <= 0)
    {
      g_set_error_literal (&op->error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                           "Fingerprint command expired");
      return 0;
    }
  return (us + 999) / 1000;
}

static gboolean
sleep_cancellable (GCancellable *cancel, guint ms)
{
  if (!cancel)
    {
      g_usleep ((gulong)ms * 1000);
      return TRUE;
    }
  GPollFD fd;
  if (!g_cancellable_make_pollfd (cancel, &fd))
    return FALSE;
  g_poll (&fd, 1, (gint)ms);
  g_cancellable_release_fd (cancel);
  return !g_cancellable_is_cancelled (cancel);
}

#ifdef g_usb_device_bulk_transfer
static gboolean
usb_transfer (GUsbDevice *usb, gboolean interrupt, guint8 ep, guint8 *buf,
              gsize len, gsize *actual, guint timeout, GCancellable *cancel,
              GError **error)
{
  return interrupt
             ? g_usb_device_interrupt_transfer (usb, ep, buf, len, actual,
                                                timeout, cancel, error)
             : g_usb_device_bulk_transfer (usb, ep, buf, len, actual, timeout,
                                           cancel, error);
}
#else
// Synchronous libgusb transfers run a GMainLoop on the shared default
// GMainContext from the calling thread, which deadlocks if completion or
// cancellation fires on the main thread before g_main_loop_run() starts.
typedef struct
{
  gint refs;
  GMutex lock;
  GCond cond;
  gboolean done;
  gboolean interrupt;
  gssize actual;
  GError *error;
  guint8 buf[576];
} Transfer;

static void
transfer_unref (Transfer *tr)
{
  if (g_atomic_int_dec_and_test (&tr->refs))
    {
      g_clear_error (&tr->error);
      g_cond_clear (&tr->cond);
      g_mutex_clear (&tr->lock);
      OPENSSL_cleanse (tr->buf, sizeof tr->buf);
      g_free (tr);
    }
}

static void
transfer_done (GObject *source, GAsyncResult *res, gpointer user_data)
{
  Transfer *tr = user_data;
  GUsbDevice *usb = G_USB_DEVICE (source);
  GError *err = NULL;
  gssize n = tr->interrupt
                 ? g_usb_device_interrupt_transfer_finish (usb, res, &err)
                 : g_usb_device_bulk_transfer_finish (usb, res, &err);
  g_mutex_lock (&tr->lock);
  tr->actual = n;
  tr->error = err;
  tr->done = TRUE;
  g_cond_signal (&tr->cond);
  g_mutex_unlock (&tr->lock);
  transfer_unref (tr);
}

static void
forward_cancel (GCancellable *outer, gpointer inner)
{
  g_cancellable_cancel (G_CANCELLABLE (inner));
}

static gboolean
usb_transfer (GUsbDevice *usb, gboolean interrupt, guint8 ep, guint8 *buf,
              gsize len, gsize *actual, guint timeout, GCancellable *cancel,
              GError **error)
{
  if (len > sizeof ((Transfer *)0)->buf)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                           "USB transfer too large");
      return FALSE;
    }
  if (g_cancellable_set_error_if_cancelled (cancel, error))
    return FALSE;
  Transfer *tr = g_new0 (Transfer, 1);
  tr->refs = 2;
  tr->interrupt = interrupt;
  g_mutex_init (&tr->lock);
  g_cond_init (&tr->cond);
  if (!(ep & 0x80) && len)
    memcpy (tr->buf, buf, len);
  g_autoptr (GCancellable) local = g_cancellable_new ();
  gulong handler = 0;
  if (cancel)
    handler = g_cancellable_connect (cancel, G_CALLBACK (forward_cancel),
                                     g_object_ref (local), g_object_unref);
  if (interrupt)
    g_usb_device_interrupt_transfer_async (usb, ep, tr->buf, len, timeout,
                                           local, transfer_done, tr);
  else
    g_usb_device_bulk_transfer_async (usb, ep, tr->buf, len, timeout, local,
                                      transfer_done, tr);
  gint64 wait_end = g_get_monotonic_time ()
                    + (gint64)(timeout + 250) * G_TIME_SPAN_MILLISECOND;
  g_mutex_lock (&tr->lock);
  while (!tr->done)
    {
      if (!g_cond_wait_until (&tr->cond, &tr->lock, wait_end))
        break;
    }
  gboolean done = tr->done;
  gssize n = tr->actual;
  GError *err = done ? g_steal_pointer (&tr->error) : NULL;
  if (done && (ep & 0x80) && n > 0 && (gsize)n <= len)
    memcpy (buf, tr->buf, (gsize)n);
  g_mutex_unlock (&tr->lock);
  if (cancel && handler)
    g_cancellable_disconnect (cancel, handler);
  if (!done)
    {
      g_cancellable_cancel (local);
      if (!g_cancellable_set_error_if_cancelled (cancel, error))
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                             "USB transfer timed out");
      transfer_unref (tr);
      return FALSE;
    }
  transfer_unref (tr);
  if (n < 0)
    {
      if (err)
        g_propagate_error (error, err);
      else
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                             "USB transfer failed");
      return FALSE;
    }
  g_clear_error (&err);
  if (actual)
    *actual = (gsize)n;
  return TRUE;
}
#endif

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
  gint64 end = until (op->deadline, 300);
  guint timeout = remaining (op, end);
  // Never cancel an in-flight OUT write mid-frame; a truncated multi-packet
  // EC command stalls endpoint 1 until a USB reset.
  gboolean ok
      = timeout
        && usb_transfer (op->usb, FALSE, 1, tx, len + 8, &n, timeout, NULL,
                         &op->error);
  OPENSSL_cleanse (tx, sizeof tx);
  if (!ok || n != len + 8)
    return -1;
  // The controller queues a response-ready notification for every command.
  // Leaving the interrupt endpoint unread eventually stalls both bulk pipes.
  for (int i = 0; i < 16; i++)
    {
      guint8 irq[4];
      timeout = remaining (op, end);
      if (!timeout
          || !usb_transfer (op->usb, TRUE, 0x82, irq, 4, &n, timeout,
                            op->cancel, &op->error)
          || n != 4)
        return -1;
      if (word (irq) & 1)
        break;
      if (i == 15)
        return -1;
    }
  timeout = remaining (op, end);
  if (!timeout
      || !usb_transfer (op->usb, FALSE, 0x81, rx, sizeof rx, &n, timeout,
                        op->cancel, &op->error))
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
protocol (Operation *op)
{
  guint8 reply[12];
  return !command (op, 11, 0, NULL, 0, reply, 12, 12) && word (reply) == 8
         && word (reply + 4) == 0x02080210;
}

static gboolean
resync (Operation *op)
{
  // Discard any outstanding transaction before accepting a new EC reply.
  guint8 discarded[576];
  gsize n = 0;
  g_clear_error (&op->error);
  gint64 end = until (op->deadline, 300);
  for (int i = 0; i < 8; i++)
    {
      guint t = remaining (op, end);
      if (!t)
        break;
      gboolean got_irq = usb_transfer (op->usb, TRUE, 0x82, discarded, 4, &n,
                                       MIN (50, t), op->cancel, NULL);
      t = remaining (op, end);
      if (!t)
        break;
      gboolean got_rx = usb_transfer (op->usb, FALSE, 0x81, discarded,
                                      sizeof discarded, &n, MIN (50, t),
                                      op->cancel, NULL);
      if (!got_irq && !got_rx)
        break;
    }
  g_clear_error (&op->error);
  OPENSSL_cleanse (discarded, sizeof discarded);
  if (protocol (op))
    return TRUE;
#ifndef g_usb_device_bulk_transfer
  g_clear_error (&op->error);
  if (remaining (op, op->deadline) && g_usb_device_reset (op->usb, NULL))
    return protocol (op);
#endif
  return FALSE;
}

static gboolean
save_state (const char *path, const void *data, gsize size, GError **error)
{
  return g_file_set_contents_full (path, data, size,
                                   G_FILE_SET_CONTENTS_CONSISTENT
                                       | G_FILE_SET_CONTENTS_DURABLE,
                                   0600, error);
}

static gboolean
equals_file (const char *path, const void *data, gsize size)
{
  g_autofree char *value = NULL;
  gsize n = 0;
  return g_file_get_contents (path, &value, &n, NULL) && size == n
         && !CRYPTO_memcmp (data, value, n);
}

static gboolean
identify_reader (Operation *op)
{
  g_autofree char *serial = trusted_port (op->usb);
  guint8 claim[419];
  if (!serial || (!protocol (op) && !resync (op))
      || command (op, 0x420, 0, NULL, 0, claim, sizeof claim, sizeof claim)
      || claim[0] != 4 || claim[129] != 4 || claim[258] != 4)
    return FALSE;
  // ASCP claim contains the device key at 129 and the ephemeral key at 258.
  g_autoptr (GChecksum) hash = g_checksum_new (G_CHECKSUM_SHA256);
  g_checksum_update (hash, (guint8 *)serial, strlen (serial));
  g_checksum_update (hash, claim + 129, 65);
  const char *pin = g_checksum_get_string (hash);
  memcpy (op->epoch, claim + 258, sizeof op->epoch);
  if (g_file_test (STATE "reader", G_FILE_TEST_EXISTS))
    return equals_file (STATE "reader", pin, 64);
  return save_state (STATE "reader", pin, 64, &op->error);
}

typedef struct
{
  guint32 mode, flags;
  gboolean slots;
} Status;

static gboolean
inspect (Operation *op, Status *s)
{
  guint8 info[512], enc[8];
  if (mode (op, 1u << 31, &s->mode)
      || command (op, INFO, 3, NULL, 0, info, 36, sizeof info)
      || word (info) != 0x20205446 || word (info + 8) != 0x9849
      || word (info + 20) != TEMPLATE_SIZE || (word (info + 24) & 65535) != 3
      || word (info + 32) != 4
      || command (op, ENC_STATUS, 0, NULL, 0, enc, 8, 8) || word (enc) != 1)
    return FALSE;
  s->flags = word (enc + 4);
  s->slots = (word (info + 24) >> 16) || word (info + 28);
  return !(s->flags & ~9u);
}

static gboolean
empty (const Status *s)
{
  return !s->mode && !s->slots && !(s->flags & 8);
}

static gboolean
prepare_seed (Operation *op, gboolean seeded)
{
  guint8 request[36] = { 4 };
  g_autofree char *token = NULL;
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
          || seeded || !op->enrolling)
        goto done;
      g_clear_error (&op->error);
      if (RAND_priv_bytes (request + 4, 32) != 1
          || !g_file_set_contents_full (STATE "seed", (char *)request + 4, 32,
                                        G_FILE_SET_CONTENTS_CONSISTENT
                                            | G_FILE_SET_CONTENTS_DURABLE,
                                        0600, &op->error))
        goto done;
    }
  // A Linux reboot can leave the same FPMCU session alive.
  token = g_compute_hmac_for_data (G_CHECKSUM_SHA256, request + 4, 32,
                                   op->epoch, sizeof op->epoch);
  if (seeded)
    ok = equals_file (STATE "session", token, 64);
  else
    ok = !command (op, SEED, 0, request, sizeof request, NULL, 0, 0)
         && save_state (STATE "session", token, 64, &op->error);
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
  gint64 outer = op->deadline;
  op->deadline = until (outer, 1100);
  gboolean ok = FALSE;
  while (remaining (op, op->deadline))
    {
      g_usleep (25000);
      int rc = command (op, CONTEXT, 1, p, sizeof p, NULL, 0, 0);
      if (rc != BUSY)
        {
          ok = !rc;
          break;
        }
    }
  op->deadline = outer;
  return ok;
}

static gboolean
bind_empty_context (Operation *op)
{
  // ready() verified an idle, empty reader. Reset if an old event remains.
  guint8 data[512];
  int rc = command (op, 0x67, 0, NULL, 0, data, 1, sizeof data);
  if (rc != EMPTY)
    return FALSE;

  // FP_CONTEXT_GET_RESULT binds the user when no user is set.
  guint8 request[36] = { 1 };
  memcpy (request + 4, op->context, 32);
  Status state;
  return !command (op, CONTEXT, 1, request, sizeof request, NULL, 0, 0)
         && inspect (op, &state) && state.flags == 9 && !state.mode
         && !state.slots;
}

static gboolean
chunks (Operation *op, GCancellable *cancel, guint chunk)
{
  for (guint off = 0; off < TEMPLATE_SIZE;)
    {
      if (g_cancellable_set_error_if_cancelled (cancel, &op->error))
        return FALSE;
      guint len = MIN (chunk, TEMPLATE_SIZE - off);
      guint32 buf[2 + UPLOAD_CHUNK / 4];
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
transfer_template (Operation *op, GCancellable *cancel, guint chunk)
{
  gint64 outer = op->deadline;
  op->deadline = until (outer, 2500);
  gboolean ok = chunks (op, cancel, chunk);
  op->deadline = outer;
  return ok;
}

static gboolean
prepare_verify (Operation *op, GCancellable *cancel)
{
  if (bind_empty_context (op) && transfer_template (op, cancel, UPLOAD_CHUNK))
    return TRUE;

  // A refused upload may have filled part of the slot. Restart before matching.
  if (g_cancellable_is_cancelled (cancel) || !resync (op))
    return FALSE;
  return context (op, op->context)
         && transfer_template (op, cancel, LEGACY_CHUNK);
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
       guint retry)
{
  gint64 deadline = until (op->deadline, 32000);
  gint64 guidance = until (deadline, 1500);
  while (g_get_monotonic_time () < deadline)
    {
      if (g_cancellable_set_error_if_cancelled (cancel, &op->error))
        return FALSE;
      guint8 data[512] = { 0 };
      gint64 outer = op->deadline;
      op->deadline = outer ? MIN (outer, deadline) : deadline;
      int rc = command (op, 0x67, 0, NULL, 0, data, 1, sizeof data);
      op->deadline = outer;
      if (rc == EMPTY)
        {
          if (retry && g_get_monotonic_time () >= guidance)
            {
              op->error = fpi_device_retry_new (retry == 4
                                                    ? FP_DEVICE_RETRY_CENTER_FINGER
                                                    : FP_DEVICE_RETRY_GENERAL);
              return FALSE;
            }
          if (!sleep_cancellable (cancel, 40))
            {
              g_cancellable_set_error_if_cancelled (cancel, &op->error);
              return FALSE;
            }
          continue;
        }
      if (rc)
        return FALSE;
      if ((data[0] & 127) == 5)
        {
          // A fingerprint event consists of the MKBP type and one
          // little-endian word.
          *value = word (data + 1);
          // A new capture must finish before the previous touch can time out.
          if (mask == EVENT_MATCH && (*value & EVENT_DOWN))
            retry = 0;
          if (*value & mask)
            return TRUE;
        }
    }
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
      // A definitive mismatch must reach PAM before any further scan.
      guint retry = 0;
      for (int attempt = 0;; attempt++)
        {
          if (g_cancellable_set_error_if_cancelled (cancel, &op->error)
              || mode (op, MATCH, NULL)
              || !event (op, cancel, EVENT_MATCH, &e, retry))
            return FALSE;
          retry = e & 15;
          if ((retry != 2 && retry != 4) || attempt == 2)
            break;
          if (mode (op, FINGER_UP, NULL)
              || !event (op, cancel, EVENT_UP, &e, retry))
            return FALSE;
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
          || !event (op, cancel, EVENT_ENROLL, &e, 0))
        return FALSE;
      int percent = (e >> 4) & 255;
      if ((e & 15) > 3 || percent > 100)
        return FALSE;
      if (percent == 100)
        return !(e & 15) && transfer_template (op, cancel, LEGACY_CHUNK)
               && proof (op);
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
      if (!event (op, cancel, EVENT_UP, &e, 0))
        return FALSE;
    }
  return FALSE;
}

static gboolean
owns_context (Operation *op, const Status *s)
{
  if (empty (s))
    return TRUE;
  g_autofree char *record = NULL;
  gsize n = 0;
  if (s->flags != 9 || (s->mode & ~(ENROLL | IMAGE | MATCH | FINGER_UP))
      || !g_file_get_contents (STATE "active", &record, &n, NULL) || n != 97
      || CRYPTO_memcmp (record, op->epoch, 65))
    return FALSE;
  // Firmware refuses a different user ID once the user flag is set.
  guint8 check[36] = { 1 };
  memcpy (check + 4, record + 65, 32);
  return !command (op, CONTEXT, 1, check, sizeof check, NULL, 0, 0);
}

static gboolean
clear_session (Operation *op, gboolean unsynced)
{
  Status state;
  for (int attempt = 0; attempt < 3; attempt++)
    {
      if ((unsynced || attempt) && !resync (op))
        continue;
      if (mode (op, 0, NULL) && !resync (op))
        continue;
      if (context (op, NULL) && inspect (op, &state) && empty (&state))
        {
          if (g_unlink (STATE "active") && errno != ENOENT)
            return FALSE;
          return TRUE;
        }
    }
  return FALSE;
}

static gboolean
ready (Operation *op, Status *s)
{
  if (!identify_reader (op) || !inspect (op, s))
    return FALSE;
  if ((s->flags & 1) && !prepare_seed (op, TRUE))
    return FALSE;
  if (!owns_context (op, s))
    return FALSE;
  if (!empty (s) || g_file_test (STATE "active", G_FILE_TEST_EXISTS))
    {
      GCancellable *cancel = op->cancel;
      op->cancel = NULL;
      gboolean cleared = clear_session (op, FALSE);
      op->cancel = cancel;
      if (!cleared
          || g_cancellable_set_error_if_cancelled (cancel, &op->error))
        return FALSE;
    }
  return TRUE;
}

static gboolean
report_match (gpointer data)
{
  GTask *task = data;
  Operation *op = g_task_get_task_data (task);
  if (!op->finished
      && !g_cancellable_is_cancelled (g_task_get_cancellable (task)))
    {
      op->reported = TRUE;
      fpi_device_verify_report (g_task_get_source_object (task),
                                FPI_MATCH_SUCCESS, NULL, NULL);
    }
  return G_SOURCE_REMOVE;
}

static void
worker (GTask *task, gpointer device, gpointer data, GCancellable *cancel)
{
  Operation *op = data;
  gboolean ok = FALSE;
  Status state;
  op->cancel = op->closing ? NULL : cancel;
  op->deadline = until (0, op->closing ? 1500 : 1600);
  if (ready (op, &state))
    {
      if (op->opening || op->closing)
        ok = TRUE;
      else if ((state.flags & 1) || prepare_seed (op, FALSE))
        {
          guint8 journal[97];
          memcpy (journal, op->epoch, 65);
          memcpy (journal + 65, op->context, 32);
          if (save_state (STATE "active", journal, sizeof journal, &op->error))
            {
              op->deadline = until (0, op->enrolling ? 180000 : 35000);
              ok = op->enrolling ? context (op, op->context)
                                 : prepare_verify (op, cancel);
              if (ok)
                ok = scan (task, op, cancel);
              if (ok && op->matched)
                {
                  // PAM disconnects on success, but the claim must outlive cleanup.
                  g_autoptr (GSource) source = g_idle_source_new ();
                  g_task_attach_source (task, source, report_match);
                }
              GError *saved = g_steal_pointer (&op->error);
              op->deadline = until (0, 1500);
              op->cancel = NULL;
              if (!clear_session (
                      op, !ok && (!saved || saved->domain != FP_DEVICE_RETRY)))
                {
                  g_clear_error (&saved);
                  g_clear_error (&op->error);
                  op->error = fpi_device_error_new_msg (
                      FP_DEVICE_ERROR_PROTO,
                      "Cannot confirm fingerprint context cleanup");
                  ok = FALSE;
                }
              else
                op->error = saved;
            }
        }
    }
  if (!op->closing)
    op->cancel = cancel;
  if (ok && !g_cancellable_is_cancelled (op->cancel))
    g_task_return_boolean (task, TRUE);
  else
    {
      if (!op->error)
        g_cancellable_set_error_if_cancelled (op->cancel, &op->error);
      g_task_return_error (
          task, op->error ? g_steal_pointer (&op->error)
                          : fpi_device_error_new (FP_DEVICE_ERROR_PROTO));
    }
}

static void
complete (GObject *source, GAsyncResult *res, gpointer unused)
{
  FpDevice *device = FP_DEVICE (source);
  Operation *op = g_task_get_task_data (G_TASK (res));
  GError *error = NULL;
  gboolean ok = g_task_propagate_boolean (G_TASK (res), &error);
  if (op->matched && !op->reported)
    report_match (G_TASK (res));
  op->finished = TRUE;
  if (op->reported)
    {
      if (error && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_warning ("google_fpmcu: post-match cleanup failed");
      g_clear_error (&error);
      fpi_device_verify_complete (device, NULL);
      return;
    }
  if (!ok || g_cancellable_set_error_if_cancelled (
                 g_task_get_cancellable (G_TASK (res)), &error))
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
      fpi_device_verify_report (device, FPI_MATCH_FAIL, NULL, NULL);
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
  g_task_set_check_cancellable (task, FALSE);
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
probe (FpDevice *device)
{
  g_autofree char *serial = trusted_port (fpi_device_get_usb_device (device));
  fpi_device_probe_complete (
      device, NULL, NULL,
      serial ? NULL : fpi_device_error_new (FP_DEVICE_ERROR_NOT_SUPPORTED));
}

static void
lifecycle_done (GObject *source, GAsyncResult *res, gpointer unused)
{
  FpDevice *device = FP_DEVICE (source);
  Operation *op = g_task_get_task_data (G_TASK (res));
  GError *error = NULL;
  g_task_propagate_boolean (G_TASK (res), &error);
  if (op->closing || error)
    {
      GError *release = NULL;
      g_usb_device_release_interface (op->usb, 0, 0, &release);
      if (error)
        g_clear_error (&release);
      else
        error = release;
    }
  if (op->closing)
    {
      // Always complete close without error so libfprint closes the USB
      // handle and fprintd releases the claim for future sessions.
      if (error)
        {
          g_warning ("google_fpmcu: close cleanup failed: %s",
                     error->message);
          g_clear_error (&error);
        }
      fpi_device_close_complete (device, NULL);
    }
  else
    {
      // libfprint only closes the USB handle on a completed close, not a failed open.
      if (error)
        g_usb_device_close (op->usb, NULL);
      fpi_device_open_complete (device, error);
    }
}

static void
lifecycle (FpDevice *d, gboolean opening)
{
  GUsbDevice *usb = fpi_device_get_usb_device (d);
  if (opening)
    {
      g_autofree char *serial = trusted_port (usb);
      GError *error = NULL;
      if (!serial || !g_usb_device_claim_interface (usb, 0, 0, &error))
        {
          g_usb_device_close (usb, NULL);
          fpi_device_open_complete (
              d, error ? error
                       : fpi_device_error_new (FP_DEVICE_ERROR_NOT_SUPPORTED));
          return;
        }
    }
  g_autoptr (GTask) task
      = g_task_new (d, opening ? fpi_device_get_cancellable (d) : NULL,
                    lifecycle_done, NULL);
  Operation *op = g_new0 (Operation, 1);
  op->usb = usb;
  op->opening = opening;
  op->closing = !opening;
  g_task_set_task_data (task, op, g_free);
  g_task_run_in_thread (task, worker);
}
static void
open_reader (FpDevice *d)
{
  lifecycle (d, TRUE);
}
static void
close_reader (FpDevice *d)
{
  lifecycle (d, FALSE);
}

static void
fpi_tod_shared_driver_init (Fpmcu *self)
{
}
static void
fpi_tod_shared_driver_class_init (FpmcuClass *klass)
{
  static const FpIdEntry ids[]
      = { { .vid = 0x18d1, .pid = 0x5403 }, { .vid = 0x18d1, .pid = 0x5402 },
          { .vid = 0, .pid = 0 } };
  FpDeviceClass *c = FP_DEVICE_CLASS (klass);
  c->id = "google_fpmcu";
  c->full_name = "Google FPMCU";
  c->type = FP_DEVICE_TYPE_USB;
  c->id_table = ids;
  c->scan_type = FP_SCAN_TYPE_PRESS;
  c->features = FP_DEVICE_FEATURE_VERIFY;
  c->nr_enroll_stages = STAGES;
  // The capacitive FPMCU stays armed while locked; disable libfprint's
  // synthetic overheat timer so continuous lock-screen verification works.
  c->temp_hot_seconds = -1;
  c->probe = probe;
  c->open = open_reader;
  c->close = close_reader;
  c->enroll = enroll;
  c->verify = verify;
}
