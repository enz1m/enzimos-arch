// SPDX-License-Identifier: LGPL-2.1-or-later
#include <fprint.h>
#include <glib-unix.h>
#include <stdio.h>
#include <string.h>

static gboolean
stop (gpointer arg)
{
  g_cancellable_cancel (arg);
  return G_SOURCE_CONTINUE;
}

static void
progress (FpDevice *d, int n, FpPrint *p, gpointer data, GError *e)
{
  printf ("%s (%d/10). Lift, move slightly and touch again.\n",
          e ? e->message : "Captured", n);
}

static int
exercise (FpDevice *d, gboolean cancel_test, GCancellable *cancel,
          GError **error)
{
  FpPrint *p = fp_print_new (d);
  fp_print_set_username (p, "fpmcu-test");
  fp_print_set_finger (p, FP_FINGER_RIGHT_INDEX);
  guint timer = 0;
  if (cancel_test)
    timer = g_timeout_add (6000, stop, cancel);
  else
    puts ("Touch with your right index finger, then lift after each capture.");
  g_autoptr (FpPrint) record
      = fp_device_enroll_sync (d, p, cancel, progress, NULL, error);
  if (timer)
    g_source_remove (timer);
  if (cancel_test
      && g_error_matches (*error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    {
      puts ("Cancelled");
      g_clear_error (error);
      return 0;
    }
  if (!record || cancel_test)
    return 1;
  puts ("Enrolled in memory only. Lift.");
  for (int n = 0; n < 2; n++)
    {
      g_usleep (2000000);
      puts (n ? "Touch with your RIGHT INDEX finger."
              : "Touch with a DIFFERENT finger.");
      gboolean match = FALSE;
      if (!fp_device_verify_sync (d, record, cancel, NULL, NULL, &match, NULL,
                                  error))
        return 1;
      printf ("%s. Lift.\n", match ? "Match" : "No match");
      if (match != n)
        return 3;
    }
  return 0;
}

int
main (int argc, char **argv)
{
  setbuf (stdout, NULL);
  if (argc != 2 || (strcmp (argv[1], "cancel") && strcmp (argv[1], "owner")))
    return 2;
  g_autoptr (FpContext) ctx = fp_context_new ();
  GPtrArray *devs = fp_context_get_devices (ctx);
  for (guint i = 0; i < devs->len; i++)
    {
      FpDevice *d = g_ptr_array_index (devs, i);
      if (strcmp (fp_device_get_driver (d), "google_fpmcu"))
        continue;
      g_autoptr (GError) error = NULL;
      g_autoptr (GCancellable) cancel = g_cancellable_new ();
      if (!fp_device_open_sync (d, NULL, &error))
        {
          g_printerr ("%s\n", error->message);
          return 1;
        }
      guint interrupt = g_unix_signal_add (SIGINT, stop, cancel);
      guint terminate = g_unix_signal_add (SIGTERM, stop, cancel);
      int status = exercise (d, !strcmp (argv[1], "cancel"), cancel, &error);
      if (error)
        {
          g_printerr ("%s\n", error->message);
          g_clear_error (&error);
        }
      if (!fp_device_close_sync (d, NULL, &error))
        {
          g_printerr ("%s\n", error->message);
          status = 1;
        }
      g_source_remove (interrupt);
      g_source_remove (terminate);
      return status;
    }
  puts ("No FPMCU");
  return 2;
}
