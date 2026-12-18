// SPDX-License-Identifier: LGPL-2.1-or-later
#include "drivers_api.h"
#define g_usb_device_bulk_transfer mock_bulk
#define g_usb_device_interrupt_transfer mock_interrupt
static gboolean mock_bulk (GUsbDevice *, guint8, guint8 *, gsize, gsize *,
                           guint, GCancellable *, GError **);
static gboolean mock_interrupt (GUsbDevice *, guint8, guint8 *, gsize, gsize *,
                                guint, GCancellable *, GError **);
#include "fpmcu.c"

static guint8 packet[528];
static guint offset;
static gboolean corrupt, wrong_secret, ready;
static guint32 result;
static guint partial, scans;
static gboolean
mock_interrupt (GUsbDevice *usb, guint8 ep, guint8 *buf, gsize size,
                gsize *actual, guint timeout, GCancellable *cancel,
                GError **error)
{
  g_assert_cmpuint (ep, ==, 0x82);
  g_assert_cmpuint (size, ==, 4);
  memset (buf, 0, 4);
  buf[0] = 1;
  *actual = 4;
  ready = TRUE;
  return TRUE;
}

static gboolean
mock_bulk (GUsbDevice *usb, guint8 ep, guint8 *buf, gsize size, gsize *actual,
           guint timeout, GCancellable *cancel, GError **error)
{
  if (ep == 1)
    {
      g_assert_cmpuint (size, <=, sizeof packet);
      g_assert_cmpuint (sum (buf, size), ==, 0);
      g_assert_cmpuint (buf[0], ==, 3);
      memcpy (packet, buf, size);
      *actual = size;
      ready = FALSE;
      return TRUE;
    }
  g_assert_true (ready);
  g_assert_cmpuint (ep, ==, 129);
  memset (buf, 0, size);
  buf[0] = 3;
  guint length = 0;
  guint cmd = packet[2] + 256 * packet[3];
  guint32 arg = word (packet + 8);
  switch (cmd)
    {
    case MODE:
      length = 4;
      memcpy (buf + 8, packet + 8, 4);
      break;
    case 0x67:
      length = 5;
      buf[8] = 5;
      scans++;
      guint32 event = result;
      if (partial)
        {
          partial--;
          event = EVENT_MATCH | 4;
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

int
main (void)
{
  g_autoptr (GTask) task = g_task_new (NULL, NULL, NULL, NULL);
  Operation op = { .enrolling = TRUE };
  result = EVENT_ENROLL | (100 << 4);
  g_assert_true (scan (task, &op, NULL));
  g_assert_cmpuint (offset, ==, TEMPLATE_SIZE);
  op.enrolling = FALSE;
  offset = 0;
  result = EVENT_MATCH | 1;
  partial = 2;
  scans = 0;
  g_assert_true (scan (task, &op, NULL));
  g_assert_true (op.matched);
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
