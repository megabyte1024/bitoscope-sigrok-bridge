/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "bridge_driver.h"

#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "bitoscope_plugin_common_cpp.h"
#include "device_entry.h"
#include "device_scan.h"
#include "sigrok_context.h"

namespace plugin = bitoscope::plugin;

namespace sigrok_bridge {

namespace {

constexpr const char* kDisplayName = "sigrok bridge";
constexpr const char* kVersion = "0.6.0";
constexpr const char* kDemoDeviceId = "demo-0";

Bridge& bridgeOf(void* user) { return *static_cast<Bridge*>(user); }

int enumerateDevices(void* user, [[maybe_unused]] const bitoscope_connection* connection,
                     bitoscope_found_devices* found) {
  return bridgeOf(user).enumerate(found);
}

int identifyDevice(void* user, const bitoscope_found_device* found, bitoscope_device* device,
                   bitoscope_reply* reply) {
  return bridgeOf(user).identify(*found, device, reply);
}

int openForSession(void* user, const bitoscope_found_device* found, [[maybe_unused]] bitoscope_device* device,
                   [[maybe_unused]] bitoscope_progress* progress, void** session, bitoscope_reply* reply) {
  return bridgeOf(user).open(*found, session, reply);
}

void closeAtSessionEnd(void* user, void* session) { bridgeOf(user).close(session); }

}

Bridge::Bridge(std::span<const DriverRow> table, DemoMode demo) : table_(table), demo_(demo) {
  if (demo_ == DemoMode::kOff) {
    std::vector<bitoscope_usb_id> ids;
    for (const DeclaredUsbId& id : declaredUsbIds(table_)) {
      ids.push_back({id.vendorId, id.productId, id.interfaceNumber, id.genericName, nullptr, nullptr});
    }
    finder_ = bitoscope_usb_finder(ids.data(), ids.size());
  }
}

Bridge::~Bridge() { bitoscope_free_finder(finder_); }

bitoscope_driver Bridge::description() {
  bitoscope_driver driver{};
  driver.display_name = kDisplayName;
  driver.version = kVersion;
  driver.user = this;
  driver.identify = identifyDevice;
  driver.open = openForSession;
  driver.close = closeAtSessionEnd;
  if (demo_ == DemoMode::kOff) {
    driver.transport = BITOSCOPE_TRANSPORT_USB;
    driver.finder = finder_;
  } else {
    driver.transport = BITOSCOPE_TRANSPORT_NONE;
    driver.enumerate = enumerateDevices;
  }
  return driver;
}

int Bridge::enumerate(bitoscope_found_devices* found) {
  static bool said = false;
  if (!said) {
    said = true;
    std::string value;
    readEnvironment("BITOSCOPE_SIGROK_BRIDGE_DEMO", value);
    plugin::log(plugin::LogLevel::warning, "BITOSCOPE_SIGROK_BRIDGE_DEMO={}: libsigrok's demo device is listed, and no "
                "real device is looked for", value);
  }
  return bitoscope_add_found_device(found, kDemoDeviceId);
}

namespace {

int answer(bitoscope_reply* reply, int status, const std::string& text) {
  if (status != BITOSCOPE_OK && !text.empty()) {
    bitoscope_reply_message(reply, text.c_str());
  }
  return status;
}

void takeScan(BridgeDevice& device, const bitoscope_found_device& found, const OneDeviceScan& scan) {
  device.row = scan.row;
  device.sdi = scan.sdi;
  device.driver = sr_dev_inst_driver_get(scan.sdi);
  device.id = found.id;
  device.sigrokConn = scan.sigrokConn;
  device.portPath = scan.portPath;
}

}

int Bridge::identify(const bitoscope_found_device& found, bitoscope_device* device, bitoscope_reply* reply) {
  std::lock_guard lock(sigrokMutex());
  const OneDeviceScan scan = demo_ == DemoMode::kOff ? scanOneDevice(table_, found) : scanDemoDevice();
  if (scan.status != BITOSCOPE_OK) {
    return answer(reply, scan.status, scan.text);
  }
  BridgeDevice described;
  takeScan(described, found, scan);
  std::string whyNot;
  return answer(reply, describeDevice(described, device, reply, whyNot), whyNot);
}

int Bridge::open(const bitoscope_found_device& found, void** session, bitoscope_reply* reply) {
  std::lock_guard lock(sigrokMutex());
  if (held_ != nullptr) {
    return answer(reply, BITOSCOPE_ERROR, std::format("sigrok bridge holds {} already", held_->id));
  }
  const OneDeviceScan scan = demo_ == DemoMode::kOff ? scanOneDevice(table_, found) : scanDemoDevice();
  if (scan.status != BITOSCOPE_OK) {
    return answer(reply, scan.status, scan.text);
  }
  auto opened = std::make_unique<BridgeDevice>();
  takeScan(*opened, found, scan);
  std::string whyNot;
  if (const int status = describeDevice(*opened, nullptr, reply, whyNot); status != BITOSCOPE_OK) {
    return answer(reply, status, whyNot);
  }
  clearLastSigrokError();
  if (openDevice(*opened) != SR_OK) {
    const std::string sigrokError = lastSigrokError();
    const std::string text = std::format("libsigrok could not open {}{}", opened->id,
                                         sigrokError.empty() ? "" : std::format(": {}", sigrokError));
    return answer(reply, claimRefusedAsBusy(sigrokError) ? BITOSCOPE_BUSY : BITOSCOPE_ERROR, text);
  }
  if (const std::string conn = currentSigrokConn(opened->sdi); !conn.empty()) {
    opened->sigrokConn = conn;
  }
  plugin::log(plugin::LogLevel::info, "{} is open and held until session ends", opened->id);
  held_ = opened.release();
  *session = held_;
  return BITOSCOPE_OK;
}

void Bridge::close(void* session) {
  std::lock_guard lock(sigrokMutex());
  auto* device = static_cast<BridgeDevice*>(session);
  if (device == held_) {
    held_ = nullptr;
  }
  if (device->capturing.load()) {
    plugin::log(plugin::LogLevel::warning, "{} is left open: capture's session was abandoned on it", device->id);
    return;
  }
  closeDevice(*device);
  delete device;
}

BridgeDevice* Bridge::heldDevice() { return held_; }

DemoMode demoModeOfEnvironment() {
  std::string text;
  return demoModeFromText(readEnvironment("BITOSCOPE_SIGROK_BRIDGE_DEMO", text) ? text.c_str() : nullptr);
}

}
