/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef BRIDGE_USB_CLAIMED_INTERFACES_H
#define BRIDGE_USB_CLAIMED_INTERFACES_H

#include <stddef.h>

#include <libusb.h>

#define MAX_CLAIMED_INTERFACES 64

struct claimed_interface {
	libusb_device_handle *handle;
	int number;
};

struct claimed_interfaces {
	struct claimed_interface entries[MAX_CLAIMED_INTERFACES];
	size_t count;
};

static int remember_claimed_interface(struct claimed_interfaces *claimed, libusb_device_handle *handle, int number)
{
	size_t i;

	for (i = 0; i < claimed->count; i++) {
		if (claimed->entries[i].handle == handle && claimed->entries[i].number == number)
			return 0;
	}
	if (claimed->count == MAX_CLAIMED_INTERFACES)
		return -1;
	claimed->entries[claimed->count].handle = handle;
	claimed->entries[claimed->count].number = number;
	claimed->count++;
	return 0;
}

static void forget_claimed_interfaces(struct claimed_interfaces *claimed, libusb_device_handle *handle)
{
	size_t i = 0;

	while (i < claimed->count) {
		if (claimed->entries[i].handle == handle)
			claimed->entries[i] = claimed->entries[--claimed->count];
		else
			i++;
	}
}

#endif
