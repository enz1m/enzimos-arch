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

static char *
internal_serial (const char *sys, guint bus, guint address)
{
  g_autofree char *dmi = g_build_filename (sys, "class/dmi/id", NULL);
  g_autofree char *path
      = g_strdup_printf ("%s/bus/usb/devices/%u-7", sys, bus);
  g_autofree char *physical = g_strdup_printf (
      "%s/devices/pci0000:00/0000:00:14.0/usb%u/%u-7", sys, bus, bus);
  g_autofree char *resolved = realpath (path, NULL);
  g_autofree char *interface = g_strdup_printf ("%s/%u-7:1.0", path, bus);
  g_autofree char *number = g_strdup_printf ("%u", address);
  g_autofree char *serial_path = g_build_filename (path, "serial", NULL);
  g_autofree char *serial = NULL;
  // Match the kernel's physical connection and current device instance, not a
  // VID/PID alias.
  if (!bus || !address || !resolved || strcmp (resolved, physical)
      || !attribute (dmi, "sys_vendor", "Google")
      || !attribute (dmi, "board_name", "Lapis")
      || !attribute (path, "removable", "fixed")
      || !attribute (path, "devpath", "7")
      || !attribute (path, "idVendor", "18d1")
      || !attribute (path, "idProduct", "5403")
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
  if (g_usb_device_get_port_number (usb) != 7)
    return NULL;
  return internal_serial ("/sys", g_usb_device_get_bus (usb),
                          g_usb_device_get_address (usb));
}
