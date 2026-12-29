/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libusb.h>

#include "bridge_usb.h"
#include "claimed_interfaces.h"

#define MAX_ENDPOINTS 64

struct watched_endpoint {
	uint16_t vendor_id;
	uint16_t product_id;
	uint8_t endpoint;
	int raw_io;
};

static pthread_mutex_t shim_lock = PTHREAD_MUTEX_INITIALIZER;

static struct watched_endpoint endpoints[MAX_ENDPOINTS];
static size_t endpoint_count;

static struct claimed_interfaces claimed;

static uint64_t transfers_completed;
static uint64_t transfers_failed;

static void complain(const char *what, const char *detail)
{
	fprintf(stderr, "bridge_usb: %s%s%s\n", what, detail ? ": " : "", detail ? detail : "");
}

static void count(uint64_t *counter)
{
	__atomic_add_fetch(counter, 1, __ATOMIC_SEQ_CST);
}

static uint64_t read_count(uint64_t *counter)
{
	return __atomic_load_n(counter, __ATOMIC_SEQ_CST);
}

#define REAL_FUNCTIONS(X) \
	X(libusb_close) \
	X(libusb_claim_interface) \
	X(libusb_submit_transfer)

struct real_functions {
#define X(name) __typeof__(&name) name;
	REAL_FUNCTIONS(X)
#undef X
};

static struct real_functions real_table;
static pthread_once_t real_once = PTHREAD_ONCE_INIT;

extern int LIBUSB_CALL shim_own_submit_transfer(struct libusb_transfer *transfer)
	__attribute__((visibility("hidden")));

static void *find_real(const char *name)
{
	void *symbol = dlsym(RTLD_NEXT, name);

	if (!symbol) {
		void *module = dlopen("libusb-1.0.so.0", RTLD_NOW | RTLD_GLOBAL);

		if (module)
			symbol = dlsym(module, name);
	}
	if (!symbol) {
		complain(name, "real function cannot be found");
		abort();
	}
	return symbol;
}

static void load_real(void)
{
	void *symbol;

#define X(name) \
	symbol = find_real(#name); \
	_Static_assert(sizeof real_table.name == sizeof symbol, "function and object pointers differ in size"); \
	memcpy(&real_table.name, &symbol, sizeof symbol);
	REAL_FUNCTIONS(X)
#undef X
	if (real_table.libusb_submit_transfer == shim_own_submit_transfer) {
		complain("libusb_submit_transfer", "real function cannot be found");
		abort();
	}
}

static const struct real_functions *real(void)
{
	pthread_once(&real_once, load_real);
	return &real_table;
}

int bridge_usb_api_version(void)
{
	return BRIDGE_USB_API_VERSION;
}

int bridge_usb_watch_endpoint(uint16_t vendor_id, uint16_t product_id, uint8_t endpoint, int raw_io)
{
	size_t i;
	int result = 0;

	if (!(endpoint & LIBUSB_ENDPOINT_IN) || !(endpoint & LIBUSB_ENDPOINT_ADDRESS_MASK))
		return -1;

	pthread_mutex_lock(&shim_lock);
	for (i = 0; i < endpoint_count; i++) {
		if (endpoints[i].vendor_id == vendor_id && endpoints[i].product_id == product_id &&
		    endpoints[i].endpoint == endpoint)
			break;
	}
	if (i == MAX_ENDPOINTS) {
		result = -1;
	} else {
		endpoints[i].vendor_id = vendor_id;
		endpoints[i].product_id = product_id;
		endpoints[i].endpoint = endpoint;
		endpoints[i].raw_io = raw_io != 0;
		if (i == endpoint_count)
			endpoint_count++;
	}
	pthread_mutex_unlock(&shim_lock);
	return result;
}

int bridge_usb_endpoint_policy(uint16_t vendor_id, uint16_t product_id, uint8_t endpoint)
{
	size_t i;
	int policy = -1;

	pthread_mutex_lock(&shim_lock);
	for (i = 0; i < endpoint_count; i++) {
		if (endpoints[i].vendor_id == vendor_id && endpoints[i].product_id == product_id &&
		    endpoints[i].endpoint == endpoint)
			policy = endpoints[i].raw_io;
	}
	pthread_mutex_unlock(&shim_lock);
	return policy;
}

int bridge_usb_transfer_failed(int status)
{
	switch (status) {
	case LIBUSB_TRANSFER_COMPLETED:
	case LIBUSB_TRANSFER_TIMED_OUT:
	case LIBUSB_TRANSFER_CANCELLED:
	case LIBUSB_TRANSFER_NO_DEVICE:
		return 0;
	default:
		return 1;
	}
}

uint64_t bridge_usb_failed_transfer_count(void)
{
	return read_count(&transfers_failed);
}

void bridge_usb_read_counters(struct bridge_usb_counters *counters)
{
	if (!counters)
		return;
	counters->raw_io_enabled = 0;
	counters->raw_io_failed = 0;
	counters->transfers_completed = read_count(&transfers_completed);
	counters->transfers_failed = read_count(&transfers_failed);
}

int LIBUSB_CALL libusb_claim_interface(libusb_device_handle *dev_handle, int interface_number)
{
	int result = real()->libusb_claim_interface(dev_handle, interface_number);
	int remembered = 0;

	if (result == 0) {
		pthread_mutex_lock(&shim_lock);
		remembered = remember_claimed_interface(&claimed, dev_handle, interface_number);
		pthread_mutex_unlock(&shim_lock);
	}
	if (remembered != 0)
		complain("too many claimed interfaces", "one more is not reset before captures");
	return result;
}

void LIBUSB_CALL libusb_close(libusb_device_handle *dev_handle)
{
	pthread_mutex_lock(&shim_lock);
	forget_claimed_interfaces(&claimed, dev_handle);
	pthread_mutex_unlock(&shim_lock);
	real()->libusb_close(dev_handle);
}

const char *bridge_usb_reset_claimed_interfaces(void)
{
	struct claimed_interfaces now;
	size_t i;

	pthread_mutex_lock(&shim_lock);
	now = claimed;
	pthread_mutex_unlock(&shim_lock);

	if (now.count == 0)
		return libusb_error_name(LIBUSB_ERROR_NOT_FOUND);
	for (i = 0; i < now.count; i++) {
		int result = libusb_set_interface_alt_setting(now.entries[i].handle, now.entries[i].number, 0);

		if (result != 0)
			return libusb_error_name(result);
	}
	return NULL;
}

static int is_watched(libusb_device_handle *handle, uint8_t endpoint)
{
	struct libusb_device_descriptor descriptor;
	size_t i;
	int watched = 0;

	if (!handle || libusb_get_device_descriptor(libusb_get_device(handle), &descriptor) != 0)
		return 0;
	pthread_mutex_lock(&shim_lock);
	for (i = 0; i < endpoint_count && !watched; i++) {
		watched = endpoints[i].vendor_id == descriptor.idVendor &&
			  endpoints[i].product_id == descriptor.idProduct && endpoints[i].endpoint == endpoint;
	}
	pthread_mutex_unlock(&shim_lock);
	return watched;
}

struct wrapped_transfer {
	struct libusb_transfer *transfer;
	libusb_transfer_cb_fn driver_callback;
};

static struct wrapped_transfer *wrapped;
static size_t wrapped_count;
static size_t wrapped_capacity;

static void LIBUSB_CALL transfer_done(struct libusb_transfer *transfer);

static int carries_shim_callback(const struct libusb_transfer *transfer)
{
	return transfer->callback == transfer_done;
}

static struct wrapped_transfer *find_wrapped_locked(struct libusb_transfer *transfer)
{
	size_t i;

	for (i = 0; i < wrapped_count; i++) {
		if (wrapped[i].transfer == transfer)
			return &wrapped[i];
	}
	return NULL;
}

static int wrap_transfer(struct libusb_transfer *transfer)
{
	struct wrapped_transfer *entry;
	int result = 0;

	pthread_mutex_lock(&shim_lock);
	entry = find_wrapped_locked(transfer);
	if (!entry) {
		if (wrapped_count == wrapped_capacity) {
			size_t capacity = wrapped_capacity ? wrapped_capacity * 2 : 64;
			struct wrapped_transfer *grown = realloc(wrapped, capacity * sizeof(*wrapped));

			if (grown) {
				wrapped = grown;
				wrapped_capacity = capacity;
			}
		}
		if (wrapped_count < wrapped_capacity) {
			entry = &wrapped[wrapped_count++];
			entry->transfer = transfer;
			entry->driver_callback = NULL;
		}
	}
	if (!entry) {
		result = -1;
	} else if (!carries_shim_callback(transfer)) {
		entry->driver_callback = transfer->callback;
		transfer->callback = transfer_done;
	}
	pthread_mutex_unlock(&shim_lock);
	return result;
}

static libusb_transfer_cb_fn unwrap_transfer(struct libusb_transfer *transfer, int *was_wrapped)
{
	struct wrapped_transfer *entry;
	libusb_transfer_cb_fn driver_callback = NULL;

	pthread_mutex_lock(&shim_lock);
	entry = find_wrapped_locked(transfer);
	*was_wrapped = entry != NULL;
	if (entry) {
		driver_callback = entry->driver_callback;
		*entry = wrapped[--wrapped_count];
		transfer->callback = driver_callback;
	}
	pthread_mutex_unlock(&shim_lock);
	return driver_callback;
}

static void LIBUSB_CALL transfer_done(struct libusb_transfer *transfer)
{
	libusb_transfer_cb_fn driver_callback;
	int was_wrapped;

	driver_callback = unwrap_transfer(transfer, &was_wrapped);
	if (!was_wrapped) {
		count(&transfers_failed);
		complain("transfer completed that shim did not submit", NULL);
		return;
	}
	count(&transfers_completed);
	if (bridge_usb_transfer_failed(transfer->status))
		count(&transfers_failed);
	if (driver_callback)
		driver_callback(transfer);
}

int LIBUSB_CALL libusb_submit_transfer(struct libusb_transfer *transfer)
{
	int was_wrapped;
	int result;

	if (transfer->type != LIBUSB_TRANSFER_TYPE_BULK || !is_watched(transfer->dev_handle, transfer->endpoint))
		return real()->libusb_submit_transfer(transfer);

	if (wrap_transfer(transfer) != 0)
		return LIBUSB_ERROR_NO_MEM;
	result = real()->libusb_submit_transfer(transfer);
	if (result != 0)
		unwrap_transfer(transfer, &was_wrapped);
	return result;
}

extern int LIBUSB_CALL shim_own_submit_transfer(struct libusb_transfer *transfer)
	__attribute__((alias("libusb_submit_transfer"), visibility("hidden")));

int bridge_usb_is_interposing(void)
{
	void *first_in_search_order = dlsym(RTLD_DEFAULT, "libusb_submit_transfer");
	__typeof__(&shim_own_submit_transfer) own = shim_own_submit_transfer;

	return memcmp(&first_in_search_order, &own, sizeof first_in_search_order) == 0;
}

int bridge_usb_test_wrap_transfer(struct libusb_transfer *transfer)
{
	return wrap_transfer(transfer);
}
