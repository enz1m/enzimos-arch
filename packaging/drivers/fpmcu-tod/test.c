// SPDX-License-Identifier: LGPL-2.1-or-later
#include "drivers_api.h"
#define g_usb_device_bulk_transfer mock_bulk
#define g_usb_device_interrupt_transfer mock_interrupt
static gboolean mock_bulk (GUsbDevice *, guint8, guint8 *, gsize, gsize *,
                           guint, GCancellable *, GError **);
static gboolean mock_interrupt (GUsbDevice *, guint8, guint8 *, gsize, gsize *,
                                guint, GCancellable *, GError **);
#include "reader.h"
#define STATE "./"
static gboolean internal, seeded, dirty, lose_stop, hang, unrelated,
    refuse_reset, no_finger, hang_secret, unresponsive;
static guint requests, resets, seed_writes;
static guint8 device_key = 1, epoch = 1;
static char *
fixture_port (GUsbDevice *usb)
{
  return internal ? g_strdup ("0123456789ABCDEF") : NULL;
}
#define trusted_port fixture_port
#include "fpmcu.c"

static guint8 packet[528];
static guint offset;
static gboolean corrupt, wrong_secret, response_ready;
static guint32 result;
static guint partial, scans, lifts;
static gboolean lifting, has_slot, refuse_bind, refuse_large;
static guint legacy_chunks;
static gboolean
mock_interrupt (GUsbDevice *usb, guint8 ep, guint8 *buf, gsize size,
                gsize *actual, guint timeout, GCancellable *cancel,
                GError **error)
{
  g_assert_cmpuint (ep, ==, 0x82);
  g_assert_cmpuint (timeout, >, 0);
  g_assert_cmpuint (timeout, <=, 300);
  if (hang || (hang_secret && cancel && (packet[2] + 256 * packet[3]) == SECRET))
    {
      g_assert_nonnull (cancel);
      GPollFD fd;
      g_assert_true (g_cancellable_make_pollfd (cancel, &fd));
      g_poll (&fd, 1, timeout);
      g_cancellable_release_fd (cancel);
      g_cancellable_set_error_if_cancelled (cancel, error);
      return FALSE;
    }
  if (unresponsive)
    {
      g_usleep ((gulong)MIN (timeout, 100) * 1000);
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                           "Mock USB timeout");
      return FALSE;
    }
  if (unrelated)
    g_usleep (MIN (timeout, 50) * 1000);
  g_assert_cmpuint (size, ==, 4);
  memset (buf, 0, 4);
  buf[0] = unrelated ? 2 : 1;
  *actual = 4;
  response_ready = TRUE;
  return TRUE;
}

static gboolean
mock_bulk (GUsbDevice *usb, guint8 ep, guint8 *buf, gsize size, gsize *actual,
           guint timeout, GCancellable *cancel, GError **error)
{
  if (ep == 1)
    {
      requests++;
      g_assert_cmpuint (size, <=, sizeof packet);
      g_assert_cmpuint (sum (buf, size), ==, 0);
      g_assert_cmpuint (buf[0], ==, 3);
      memcpy (packet, buf, size);
      *actual = size;
      response_ready = FALSE;
      return TRUE;
    }
  if (unresponsive)
    {
      g_usleep ((gulong)MIN (timeout, 100) * 1000);
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                           "Mock USB timeout");
      return FALSE;
    }
  if (!error)
    return FALSE;
  g_assert_true (response_ready);
  g_assert_cmpuint (ep, ==, 129);
  memset (buf, 0, size);
  buf[0] = 3;
  guint length = 0;
  guint cmd = packet[2] + 256 * packet[3];
  guint32 arg = word (packet + 8);
  switch (cmd)
    {
    case 11:
      length = 12;
      buf[8] = 8;
      buf[12] = 16;
      buf[13] = 2;
      buf[14] = 8;
      buf[15] = 2;
      break;
    case 0x420:
      length = 419;
      buf[8] = buf[8 + 129] = buf[8 + 258] = 4;
      buf[8 + 130] = device_key;
      buf[8 + 259] = epoch;
      break;
    case INFO:
      {
        guint32 info[9]
            = { 0x20205446, 9, 0x9849, 1, 6, TEMPLATE_SIZE, 3, 0, 4 };
        if (has_slot)
          info[6] |= 1 << 16;
        length = sizeof info;
        memcpy (buf + 8, info, length);
        break;
      }
    case SEED:
      seed_writes++;
      break;
    case ENC_STATUS:
      length = 8;
      buf[8] = 1;
      buf[12] = (seeded ? 1 : 0) | (dirty ? 8 : 0);
      break;
    case CONTEXT:
      if (!arg)
        {
          resets++;
          if (refuse_reset && dirty)
            {
              buf[2] = 4;
              break;
            }
          offset = 0;
          dirty = has_slot = FALSE;
        }
      else if (refuse_bind)
        {
          refuse_bind = FALSE;
          buf[2] = 4;
        }
      else if (dirty && packet[12] != 2)
        buf[2] = 4;
      else if (packet[12])
        dirty = TRUE;
      break;
    case MODE:
      lifting = arg == FINGER_UP;
      if (!arg && lose_stop)
        {
          lose_stop = FALSE;
          return FALSE;
        }
      if (arg == (1u << 31))
        memset (packet + 8, 0, 4);
      length = 4;
      memcpy (buf + 8, packet + 8, 4);
      break;
    case 0x67:
      if (no_finger)
        {
          buf[2] = EMPTY;
          break;
        }
      length = 5;
      buf[8] = 5;
      guint32 event = result;
      if (lifting)
        {
          lifts++;
          event = EVENT_UP;
        }
      else
        {
          scans++;
          if (partial)
            {
              partial--;
              event = EVENT_MATCH | (partial == 1 ? 2 : 4);
            }
        }
      memcpy (buf + 9, &event, 4);
      break;
    case FRAME:
      g_assert_cmpuint (arg, ==, (1u << 28) + offset);
      length = word (packet + 12);
      if (!offset)
        buf[8] = 4;
      offset += length;
      break;
    case TEMPLATE:
      if (refuse_large && arg && word (packet + 12) == UPLOAD_CHUNK)
        {
          refuse_large = FALSE;
          buf[2] = 4;
          break;
        }
      if (word (packet + 12) == LEGACY_CHUNK)
        legacy_chunks++;
      has_slot = TRUE;
      g_assert_cmpuint (arg, ==, offset);
      offset += word (packet + 12) & 0x7fffffff;
      g_assert_cmpuint (word (packet + 12) >> 31, ==, offset == TEMPLATE_SIZE);
      g_assert_cmpuint (packet[16], ==, arg ? 0 : 4);
      break;
    case SECRET:
      length = 32;
      memset (buf + 8, wrong_secret ? 2 : 1, 32);
      break;
    default:
      g_assert_not_reached ();
    }
  *actual = length + 8;
  buf[4] = length;
  buf[5] = length >> 8;
  buf[1] = -sum (buf, *actual) + corrupt;
  return TRUE;
}

static void
test_ownership (void)
{
  Operation op = { .enrolling = TRUE };
  op.deadline = until (0, 2000);
  internal = FALSE;
  g_assert_false (ready (&op, &(Status){ 0 }));
  g_assert_cmpuint (requests, ==, 0);
  internal = TRUE;
  Status state;
  g_assert_true (ready (&op, &state));
  g_assert_true (prepare_seed (&op, FALSE));
  g_assert_cmpuint (seed_writes, ==, 1);
  seeded = TRUE;
  op.opening = TRUE;
  g_assert_true (ready (&op, &state));
  op.opening = FALSE;
  g_assert_cmpuint (seed_writes, ==, 1);
  device_key++;
  g_assert_false (ready (&op, &state));
  device_key--;
  epoch++;
  g_assert_false (ready (&op, &state));
  epoch--;
  dirty = TRUE;
  g_assert_false (ready (&op, &state));
  g_assert_cmpuint (resets, ==, 0);
  guint8 journal[97] = { 0 };
  memcpy (journal, op.epoch, 65);
  journal[65] = 3;
  g_assert_true (save_state (STATE "active", journal, sizeof journal, NULL));
  g_assert_false (ready (&op, &state));
  g_assert_cmpuint (resets, ==, 0);
  journal[65] = 2;
  g_assert_true (save_state (STATE "active", journal, sizeof journal, NULL));
  refuse_reset = TRUE;
  g_assert_false (ready (&op, &state));
  g_assert_true (dirty);
  g_assert_true (g_file_test (STATE "active", G_FILE_TEST_EXISTS));
  resets = 0;
  refuse_reset = FALSE;
  lose_stop = TRUE;
  g_assert_true (ready (&op, &state));
  g_assert_cmpuint (resets, ==, 1);
  g_assert_false (dirty);
  g_assert_false (g_file_test (STATE "active", G_FILE_TEST_EXISTS));
  offset = 0;
}

static void
put_attr (const char *base, const char *name, const char *value)
{
  g_autofree char *path = g_build_filename (base, name, NULL);
  g_autofree char *dir = g_path_get_dirname (path);
  g_assert_cmpint (g_mkdir_with_parents (dir, 0700), ==, 0);
  g_assert_true (g_file_set_contents (path, value, -1, NULL));
}

static void
test_port (void)
{
  g_autofree char *sys = g_get_current_dir ();
  g_autofree char *usb = g_build_filename (
      sys, "devices/pci0000:00/0000:00:14.0/usb3/3-7", NULL);
  g_autofree char *iface = g_build_filename (usb, "3-7:1.0", NULL);
  put_attr (sys, "class/dmi/id/board_name", "Lapis");
  put_attr (sys, "class/dmi/id/sys_vendor", "Google");
  put_attr (sys, "class/dmi/id/product_name", "Lapis");
  put_attr (sys, "class/dmi/id/bios_version", "Google_Lapis.1");
  put_attr (sys, "bus/acpi/devices/GOOG0005:00/status", "15");
  put_attr (sys, "bus/platform/devices/GOOG0016:00/hwid", "LAPIS SKU");
  g_assert_cmpint (g_mkdir_with_parents ("bus/usb/devices", 0700), ==, 0);
  g_assert_cmpint (symlink (usb, "bus/usb/devices/3-7"), ==, 0);
  put_attr (usb, "removable", "fixed");
  put_attr (usb, "devpath", "7");
  put_attr (usb, "devnum", "4");
  put_attr (usb, "idVendor", "18d1");
  put_attr (usb, "idProduct", "5403");
  put_attr (usb, "serial", "0123456789ABCDEF");
  put_attr (usb, "bNumInterfaces", " 1\n");
  put_attr (usb, "bConfigurationValue", "1");
  put_attr (iface, "bInterfaceNumber", "00");
  put_attr (iface, "bAlternateSetting", " 0");
  put_attr (iface, "bInterfaceClass", "ff");
  put_attr (iface, "bInterfaceSubClass", "5a");
  put_attr (iface, "bInterfaceProtocol", "00");
  put_attr (iface, "bNumEndpoints", "03");
  put_attr (iface, "ep_01/bmAttributes", "02");
  put_attr (iface, "ep_01/wMaxPacketSize", "0040");
  put_attr (iface, "ep_81/bmAttributes", "02");
  put_attr (iface, "ep_81/wMaxPacketSize", "0040");
  put_attr (iface, "ep_82/bmAttributes", "03");
  put_attr (iface, "ep_82/wMaxPacketSize", "0004");
  g_autofree char *serial = internal_serial (sys, 3, 4, 7);
  g_assert_cmpstr (serial, ==, "0123456789ABCDEF");
  g_assert_null (internal_serial (sys, 3, 5, 7));
  g_assert_null (internal_serial (sys, 3, 4, 6));
  put_attr (sys, "class/dmi/id/board_name", "Moonstone");
  g_assert_null (internal_serial (sys, 3, 4, 7));
  put_attr (sys, "class/dmi/id/board_name", "Ruby");
  g_assert_null (internal_serial (sys, 3, 4, 7));
  put_attr (sys, "class/dmi/id/board_name", "Lapis");
  put_attr (sys, "class/dmi/id/product_name", "Ruby");
  g_assert_null (internal_serial (sys, 3, 4, 7));
  put_attr (sys, "class/dmi/id/product_name", "Lapis");
  put_attr (sys, "class/dmi/id/bios_version", "Google_Ruby.1");
  g_assert_null (internal_serial (sys, 3, 4, 7));
  put_attr (sys, "class/dmi/id/bios_version", "Google_Lapis.1");
  put_attr (sys, "bus/platform/devices/GOOG0016:00/hwid", "RUBY SKU");
  g_assert_null (internal_serial (sys, 3, 4, 7));
  put_attr (sys, "bus/platform/devices/GOOG0016:00/hwid", "LAPIS SKU");
  put_attr (sys, "bus/platform/devices/GOOG0016:00/fwid", "Google_Moonstone.1");
  g_assert_null (internal_serial (sys, 3, 4, 7));
  put_attr (sys, "bus/platform/devices/GOOG0016:00/fwid", "Google_Lapis.1");
  g_autofree char *restored = internal_serial (sys, 3, 4, 7);
  g_assert_cmpstr (restored, ==, serial);
  put_attr (usb, "idProduct", "5402");
  g_assert_null (internal_serial (sys, 3, 4, 7));
  put_attr (sys, "class/dmi/id/board_name", "Ruby");
  put_attr (sys, "class/dmi/id/product_name", "Ruby");
  put_attr (sys, "class/dmi/id/bios_version", "Google_Ruby.1");
  put_attr (sys, "bus/platform/devices/GOOG0016:00/hwid", "RUBY SKU");
  g_assert_null (internal_serial (sys, 3, 4, 7));
  put_attr (sys, "bus/platform/devices/GOOG0016:00/fwid", "Google_Ruby.1");
  g_autofree char *ruby = internal_serial (sys, 3, 4, 7);
  g_assert_cmpstr (ruby, ==, serial);
  g_assert_null (internal_serial (sys, 3, 4, 6));
  put_attr (usb, "idProduct", "5403");
  g_assert_null (internal_serial (sys, 3, 4, 7));
  put_attr (sys, "class/dmi/id/board_name", "Lapis");
  put_attr (sys, "class/dmi/id/product_name", "Lapis");
  put_attr (sys, "class/dmi/id/bios_version", "Google_Lapis.1");
  put_attr (sys, "bus/platform/devices/GOOG0016:00/hwid", "LAPIS SKU");
  put_attr (sys, "bus/platform/devices/GOOG0016:00/fwid", "Google_Lapis.1");
  put_attr (usb, "idProduct", "5403");
  put_attr (usb, "removable", "removable");
  g_assert_null (internal_serial (sys, 3, 4, 7));
  put_attr (usb, "removable", "fixed");
  put_attr (iface, "ep_82/bmAttributes", "02");
  g_assert_null (internal_serial (sys, 3, 4, 7));
}

static gboolean
password_ready (gpointer arg)
{
  g_cancellable_cancel (arg);
  return G_SOURCE_REMOVE;
}

static void
hung_reader (GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
  Operation op = { .cancel = cancel };
  g_assert_false (protocol (&op));
  g_assert_error (op.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error (&op.error);
  g_task_return_boolean (task, TRUE);
}

static void
finished (GObject *source, GAsyncResult *result, gpointer loop)
{
  g_assert_true (g_task_propagate_boolean (G_TASK (result), NULL));
  g_main_loop_quit (loop);
}

static void
test_deadlines (void)
{
  g_autoptr (GMainLoop) loop = g_main_loop_new (NULL, FALSE);
  g_autoptr (GCancellable) cancel = g_cancellable_new ();
  g_autoptr (GTask) task = g_task_new (NULL, cancel, finished, loop);
  g_task_set_check_cancellable (task, FALSE);
  hang = TRUE;
  gint64 start = g_get_monotonic_time ();
  g_task_run_in_thread (task, hung_reader);
  g_timeout_add (40, password_ready, cancel);
  g_main_loop_run (loop);
  g_assert_cmpint (g_get_monotonic_time () - start, <, 250000);
  hang = FALSE;
  unrelated = TRUE;
  Operation op = { 0 };
  start = g_get_monotonic_time ();
  g_assert_false (protocol (&op));
  g_assert_cmpint (g_get_monotonic_time () - start, <, 450000);
  g_clear_error (&op.error);
  unrelated = FALSE;
}

typedef struct
{
  GMainLoop *loop;
  gboolean ok;
  GError *error;
} Wait;

static void
worker_done (GObject *source, GAsyncResult *res, gpointer user_data)
{
  Wait *w = user_data;
  w->ok = g_task_propagate_boolean (G_TASK (res), &w->error);
  g_main_loop_quit (w->loop);
}

static void
run_worker (Operation *op, guint cancel_ms, Wait *w, gint64 *elapsed)
{
  memset (w, 0, sizeof *w);
  w->loop = g_main_loop_new (NULL, FALSE);
  g_autoptr (GCancellable) cancel = g_cancellable_new ();
  g_autoptr (GTask) task = g_task_new (NULL, cancel, worker_done, w);
  g_task_set_task_data (task, op, NULL);
  g_task_set_check_cancellable (task, FALSE);
  gint64 start = g_get_monotonic_time ();
  g_task_run_in_thread (task, worker);
  guint tid = 0;
  if (cancel_ms)
    tid = g_timeout_add (cancel_ms, password_ready, cancel);
  g_main_loop_run (w->loop);
  if (tid && !g_cancellable_is_cancelled (cancel))
    g_source_remove (tid);
  *elapsed = g_get_monotonic_time () - start;
  g_main_loop_unref (w->loop);
}

static void
test_cancel_and_close (void)
{
  Wait w;
  gint64 elapsed = 0;

  // 1. Cancel during a verify that is waiting for a finger.
  Operation op = { 0 };
  op.context[0] = 2;
  op.record[0] = 4;
  offset = 0;
  no_finger = TRUE;
  run_worker (&op, 40, &w, &elapsed);
  no_finger = FALSE;
  g_assert_false (w.ok);
  g_assert_error (w.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error (&w.error);
  g_assert_cmpint (elapsed, <, 500000);
  g_assert_false (dirty);
  g_assert_false (g_file_test (STATE "active", G_FILE_TEST_EXISTS));

  // 2. Cancel during a match (while proof reads the device secret).
  memset (&op, 0, sizeof op);
  op.context[0] = 2;
  op.record[0] = 4;
  offset = 0;
  result = EVENT_MATCH | 1;
  hang_secret = TRUE;
  run_worker (&op, 40, &w, &elapsed);
  hang_secret = FALSE;
  g_assert_false (w.ok);
  g_assert_false (op.matched);
  g_assert_error (w.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error (&w.error);
  g_assert_cmpint (elapsed, <, 500000);
  g_assert_false (dirty);
  g_assert_false (g_file_test (STATE "active", G_FILE_TEST_EXISTS));

  // 3. Close after a failed cancel stays bounded, and the next open recovers.
  memset (&op, 0, sizeof op);
  op.context[0] = 2;
  op.record[0] = 4;
  offset = 0;
  no_finger = TRUE;
  refuse_reset = TRUE;
  run_worker (&op, 40, &w, &elapsed);
  no_finger = FALSE;
  g_assert_false (w.ok);
  g_assert_error (w.error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO);
  g_clear_error (&w.error);
  g_assert_cmpint (elapsed, <, 2000000);
  g_assert_true (dirty);
  g_assert_true (g_file_test (STATE "active", G_FILE_TEST_EXISTS));

  Operation close_op = { .closing = TRUE };
  unresponsive = TRUE;
  run_worker (&close_op, 0, &w, &elapsed);
  unresponsive = FALSE;
  g_assert_false (w.ok);
  g_clear_error (&w.error);
  g_assert_cmpint (elapsed, <, 2000000);

  refuse_reset = FALSE;
  Operation open_op = { .opening = TRUE };
  run_worker (&open_op, 0, &w, &elapsed);
  g_assert_true (w.ok);
  g_assert_no_error (w.error);
  g_assert_false (dirty);
  g_assert_false (g_file_test (STATE "active", G_FILE_TEST_EXISTS));
  offset = 0;
}

static void
test_driver_class (void)
{
  FpDeviceClass *cls = g_type_class_ref (fpi_tod_shared_driver_get_type ());
  g_assert_nonnull (cls);
  g_assert_cmpint (cls->temp_hot_seconds, ==, -1);
  g_type_class_unref (cls);
}

int
main (void)
{
  test_driver_class ();
  test_port ();
  test_ownership ();
  test_deadlines ();
  test_cancel_and_close ();
  g_autoptr (GTask) task = g_task_new (NULL, NULL, NULL, NULL);
  Operation op = { .enrolling = TRUE };
  result = EVENT_ENROLL | (100 << 4);
  g_assert_true (scan (task, &op, NULL));
  g_assert_cmpuint (offset, ==, TEMPLATE_SIZE);
  op.enrolling = FALSE;
  op.context[0] = 2;
  no_finger = TRUE;
  for (int failure = 0; failure < 3; failure++)
    {
      dirty = has_slot = FALSE;
      offset = resets = legacy_chunks = 0;
      refuse_bind = failure == 1;
      refuse_large = failure == 2;
      g_assert_true (prepare_verify (&op, NULL));
      g_assert_cmpuint (resets, ==, failure ? 1 : 0);
      g_assert_cmpuint (legacy_chunks, ==, failure ? 179 : 0);
      g_assert_cmpuint (offset, ==, TEMPLATE_SIZE);
    }
  op.context[0] = 0;
  result = EVENT_MATCH | 1;
  guint32 event_word;
  g_assert_false (event (&op, NULL, EVENT_UP, &event_word, 4));
  g_assert_error (op.error, FP_DEVICE_RETRY, FP_DEVICE_RETRY_CENTER_FINGER);
  g_clear_error (&op.error);
  no_finger = FALSE;
  lifts = 0;
  partial = 2;
  scans = 0;
  g_assert_true (scan (task, &op, NULL));
  g_assert_true (op.matched);
  g_assert_cmpuint (lifts, ==, 2);
  g_assert_cmpuint (scans, ==, 3);
  g_assert_cmpuint (offset, ==, TEMPLATE_SIZE);
  wrong_secret = TRUE;
  offset = 0;
  g_assert_false (scan (task, &op, NULL));
  g_assert_false (op.matched);
  wrong_secret = FALSE;
  offset = 0;
  partial = 3;
  scans = 0;
  g_assert_false (scan (task, &op, NULL));
  g_assert_error (op.error, FP_DEVICE_RETRY, FP_DEVICE_RETRY_CENTER_FINGER);
  g_clear_error (&op.error);
  g_assert_cmpuint (scans, ==, 3);
  offset = 0;
  scans = 0;
  result = EVENT_MATCH;
  g_assert_true (scan (task, &op, NULL));
  g_assert_false (op.matched);
  g_assert_cmpuint (scans, ==, 1);
  offset = 0;
  result = EVENT_MATCH | 1 | (1 << 12);
  g_assert_false (scan (task, &op, NULL));
  corrupt = TRUE;
  g_assert_cmpint (mode (&op, 0, NULL), !=, 0);
  return 0;
}
