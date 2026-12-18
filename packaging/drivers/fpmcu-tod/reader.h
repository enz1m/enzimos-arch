// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <stdlib.h>

static gboolean
attribute (const char *dir, const char *path, const char *expected)
{
  g_autofree char *name = g_build_filename (dir, path, NULL);
  g_autofree char *value = NULL;
  return g_file_get_contents (name, &value, NULL, NULL)
         && !strcmp (g_strstrip (value), expected);
}

typedef struct
{
  const char *board;
  const char *controller;
  guint port;
  const char *vendor;
  const char *product;
} ReaderRoute;

static const ReaderRoute routes[] = {
  { "Lapis", "0000:00:14.0", 7, "18d1", "5403" },
  { "Ruby", "0000:00:14.0", 7, "18d1", "5402" },
};

static gboolean
board_matches (const char *sys, const char *dmi, const char *board)
{
  g_autofree char *efi = g_build_filename (sys, "firmware/efi", NULL);
  g_autofree char *gsc = g_build_filename (sys, "bus/acpi/devices/GOOG0005:00", NULL);
  g_autofree char *platform = g_build_filename (sys, "bus/platform/devices", NULL);
  g_autofree char *bios = g_build_filename (dmi, "bios_version", NULL);
  g_autofree char *pattern = g_strdup_printf ("^Google_%s[.][0-9]+([.][0-9]+)*$", board);
  g_autofree char *upper = g_ascii_strup (board, -1);
  g_autofree char *version = NULL;
  g_autoptr (GDir) devices = g_dir_open (platform, 0, NULL);
  if (!devices || g_file_test (efi, G_FILE_TEST_EXISTS)
      || !g_file_test (gsc, G_FILE_TEST_IS_DIR)
      || !attribute (dmi, "sys_vendor", "Google")
      || !attribute (dmi, "product_name", board)
      || !attribute (dmi, "board_name", board)
      || !g_file_get_contents (bios, &version, NULL, NULL)
      || !g_regex_match_simple (pattern, g_strstrip (version), 0, 0))
    return FALSE;

  const char *device;
  while ((device = g_dir_read_name (devices)))
    {
      if (!g_str_has_prefix (device, "GOOG0016:") && !g_str_has_prefix (device, "GGL0001:"))
        continue;
      const char *fields[] = { "fwid", "frid", "hwid" };
      for (guint i = 0; i < G_N_ELEMENTS (fields); i++)
        {
          g_autofree char *path = g_build_filename (platform, device, fields[i], NULL);
          g_autofree char *value = NULL;
          g_autoptr (GError) error = NULL;
          if (!g_file_get_contents (path, &value, NULL, &error))
            {
              if (g_error_matches (error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
                continue;
              return FALSE;
            }
          g_strstrip (value);
          if (!strcmp (fields[i], "hwid"))
            {
              value[strcspn (value, " ")] = 0;
              if (strcmp (value, upper))
                return FALSE;
            }
          else if (!g_regex_match_simple (pattern, value, 0, 0))
            return FALSE;
        }
    }
  return TRUE;
}

static char *
internal_serial (const char *sys, guint bus, guint address, guint port)
{
  g_autofree char *dmi = g_build_filename (sys, "class/dmi/id", NULL);
  const ReaderRoute *route = NULL;
  for (guint i = 0; i < G_N_ELEMENTS (routes); i++)
    if (routes[i].port == port && board_matches (sys, dmi, routes[i].board))
      {
        route = &routes[i];
        break;
      }
  if (!route)
    return NULL;

  g_autofree char *devpath = g_strdup_printf ("%u", port);
  g_autofree char *path
      = g_strdup_printf ("%s/bus/usb/devices/%u-%u", sys, bus, port);
  g_autofree char *physical = g_strdup_printf (
      "%s/devices/pci0000:00/%s/usb%u/%u-%u", sys, route->controller, bus, bus, port);
  g_autofree char *resolved = realpath (path, NULL);
  g_autofree char *interface = g_strdup_printf ("%s/%u-%u:1.0", path, bus, port);
  g_autofree char *number = g_strdup_printf ("%u", address);
  g_autofree char *serial_path = g_build_filename (path, "serial", NULL);
  g_autofree char *serial = NULL;
  // Match the kernel's physical connection and current device instance, not a
  // VID/PID alias.
  if (!bus || !address || !resolved || strcmp (resolved, physical)
      || !attribute (path, "removable", "fixed")
      || !attribute (path, "devpath", devpath)
      || !attribute (path, "idVendor", route->vendor)
      || !attribute (path, "idProduct", route->product)
      || !attribute (path, "bNumInterfaces", "1")
      || !attribute (path, "bConfigurationValue", "1")
      || !attribute (interface, "bInterfaceNumber", "00")
      || !attribute (interface, "bAlternateSetting", "0")
      || !attribute (interface, "bInterfaceClass", "ff")
      || !attribute (interface, "bInterfaceSubClass", "5a")
      || !attribute (interface, "bInterfaceProtocol", "00")
      || !attribute (interface, "bNumEndpoints", "03")
      || !attribute (interface, "ep_01/bmAttributes", "02")
      || !attribute (interface, "ep_01/wMaxPacketSize", "0040")
      || !attribute (interface, "ep_81/bmAttributes", "02")
      || !attribute (interface, "ep_81/wMaxPacketSize", "0040")
      || !attribute (interface, "ep_82/bmAttributes", "03")
      || !attribute (interface, "ep_82/wMaxPacketSize", "0004")
      || !g_file_get_contents (serial_path, &serial, NULL, NULL)
      || strlen (g_strstrip (serial)) != 16
      || strspn (serial, "0123456789ABCDEFabcdef") != 16
      || !attribute (path, "devnum", number))
    return NULL;
  return g_steal_pointer (&serial);
}

static char *
trusted_port (GUsbDevice *usb)
{
  return internal_serial ("/sys", g_usb_device_get_bus (usb),
                          g_usb_device_get_address (usb),
                          g_usb_device_get_port_number (usb));
}
