/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "sigrok_context.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>

#include <glib.h>

#include <bridge_usb/bridge_usb.h>

#include "bitoscope_driver.h"
#include "bitoscope_plugin_common_cpp.h"

#include "listing_rules.h"
#include "path_text.h"
#include "usb_id_table.h"

namespace plugin = bitoscope::plugin;

namespace sigrok_bridge {

namespace {

constexpr size_t kLineBytes = 1024;

struct LastError {
  std::mutex mutex;
  char text[kLineBytes] = "";
};

LastError& lastError() {
  static LastError instance;
  return instance;
}

struct ActiveLineWatch {
  std::mutex mutex;
  const char* line = nullptr;
  bool seen = false;
  int chosenLevel = SR_LOG_SPEW;
};

ActiveLineWatch& activeLineWatch() {
  static ActiveLineWatch instance;
  return instance;
}

bool noteWatchedLineAndAllowForward(int level, const char* line) {
  ActiveLineWatch& watch = activeLineWatch();
  std::lock_guard lock(watch.mutex);
  if (watch.line == nullptr) {
    return true;
  }
  if (std::strcmp(line, watch.line) == 0) {
    watch.seen = true;
  }
  return level <= watch.chosenLevel;
}

plugin::LogLevel bitoscopeLevel(int sigrokLevel) {
  switch (severityOfSigrokLevel(sigrokLevel)) {
    case LogSeverity::kError:
      return plugin::LogLevel::error;
    case LogSeverity::kWarning:
      return plugin::LogLevel::warning;
    case LogSeverity::kInfo:
      return plugin::LogLevel::info;
    case LogSeverity::kDebug:
      break;
  }
  return plugin::LogLevel::debug;
}

int forwardLog(void* data, int level, const char* format, va_list args) noexcept {
  (void)data;
  try {
    char line[kLineBytes];
    const int length = std::vsnprintf(line, sizeof(line), format, args);
    if (length < 0) {
      std::snprintf(line, sizeof(line), "(log line that could not be formatted: %s)", format);
    }
    size_t size = std::char_traits<char>::length(line);
    while (size > 0 && (line[size - 1] == '\n' || line[size - 1] == '\r' || line[size - 1] == ' ')) {
      line[--size] = '\0';
    }
    if (isProblemLevel(level)) {
      LastError& last = lastError();
      std::lock_guard lock(last.mutex);
      std::memcpy(last.text, line, size + 1);
    }
    if (noteWatchedLineAndAllowForward(level, line)) {
      plugin::log(bitoscopeLevel(level), "libsigrok: {}", line);
    }
  } catch (...) {
  }
  return 0;
}

#ifdef _WIN32
std::filesystem::path executableDirectory() {
  std::wstring path(MAX_PATH, L'\0');
  for (;;) {
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0) {
      return {};
    }
    if (length < path.size()) {
      path.resize(length);
      break;
    }
    path.resize(path.size() * 2);
  }
  return std::filesystem::path(path).parent_path();
}
#else
std::filesystem::path executableDirectory() {
  std::error_code error;
  const std::filesystem::path path = std::filesystem::read_symlink("/proc/self/exe", error);
  return error ? std::filesystem::path() : path.parent_path();
}
#endif

std::filesystem::path systemFirmwareDirectory() {
#ifdef _WIN32
  return L"C:\\Program Files (x86)\\sigrok\\PulseView\\share\\sigrok-firmware";
#else
  std::error_code ignored;
  for (const char* candidate : {"/usr/local/share/sigrok-firmware", "/usr/share/sigrok-firmware"}) {
    if (std::filesystem::is_directory(candidate, ignored)) {
      return candidate;
    }
  }
  return "/usr/share/sigrok-firmware";
#endif
}

void chooseFirmwareDirectory() {
  std::string userValue;
  const bool userSetIt = readEnvironment("SIGROK_FIRMWARE_DIR", userValue);
  const std::filesystem::path beside = executableDirectory() / "sigrok-firmware";
  const std::filesystem::path systemDirectory = systemFirmwareDirectory();
  std::error_code ignored;
  const std::string choice =
      firmwareDirectoryChoice(userSetIt, bitoscope::display_text::pathText(beside), std::filesystem::is_directory(beside, ignored),
                              bitoscope::display_text::pathText(systemDirectory), std::filesystem::is_directory(systemDirectory, ignored));
  if (userSetIt) {
    plugin::log(plugin::LogLevel::info, "firmware directory from SIGROK_FIRMWARE_DIR: {}", userValue);
  } else if (choice.empty()) {
    plugin::log(plugin::LogLevel::info, "no sigrok-firmware directory found: units that need firmware fail");
  } else {
    g_setenv("SIGROK_FIRMWARE_DIR", choice.c_str(), TRUE);
    plugin::log(plugin::LogLevel::info, "firmware directory: {}", choice);
  }
}

}

std::recursive_mutex& sigrokMutex() {
  static std::recursive_mutex mutex;
  return mutex;
}

#ifdef _WIN32
bool readEnvironment(const char* name, std::string& value) {
  char buffer[512];
  const DWORD length = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
  if (length == 0) {
    return false;
  }
  if (length < sizeof(buffer)) {
    value.assign(buffer, length);
    return true;
  }
  std::string large(length, '\0');
  const DWORD copied = GetEnvironmentVariableA(name, large.data(), length);
  if (copied == 0 || copied >= length) {
    return false;
  }
  large.resize(copied);
  value = std::move(large);
  return true;
}
#else
bool readEnvironment(const char* name, std::string& value) {
  const char* text = std::getenv(name);
  if (text == nullptr || text[0] == '\0') {
    return false;
  }
  value = text;
  return true;
}
#endif

sr_context* sigrokContext() {
  std::lock_guard lock(sigrokMutex());
  static bool tried = false;
  static sr_context* context = nullptr;
  if (tried) {
    return context;
  }
  tried = true;

  sr_log_callback_set(forwardLog, nullptr);
  std::string levelText;
  const bool hasLevel = readEnvironment("BITOSCOPE_SIGROK_BRIDGE_LOGLEVEL", levelText);
  sr_log_loglevel_set(sigrokLogLevelFromText(hasLevel ? levelText.c_str() : nullptr));
  chooseFirmwareDirectory();
  setUpUsbShim();

  const int status = sr_init(&context);
  if (status != SR_OK) {
    plugin::log(plugin::LogLevel::error, "sr_init failed: {}", sr_strerror(status));
    context = nullptr;
  }
  return context;
}

namespace {

std::atomic<bool>& rawIoOffForTest() {
  static std::atomic<bool> off{false};
  return off;
}

}

bool usbRawIoOffForTest() { return rawIoOffForTest().load(); }

bool setUpUsbShim() {
  if (bridge_usb_api_version() != BRIDGE_USB_API_VERSION) {
    plugin::log(plugin::LogLevel::error, "USB shim beside driver is version {} and bridge was built for version {}: "
                "USB captures will not work until both are from one build", bridge_usb_api_version(),
                BRIDGE_USB_API_VERSION);
    return false;
  }
#ifndef _WIN32
  if (!bridge_usb_is_interposing()) {
    plugin::log(plugin::LogLevel::error, "libusb_submit_transfer() is not USB shim's in this process (libusb comes "
                "before libbridge_usb.so in lookup order): failed USB transfers would go unseen");
    return false;
  }
#endif
  bool rawIoOff = false;
#ifdef _WIN32
  std::string hook;
  rawIoOff = readEnvironment("BITOSCOPE_SIGROK_BRIDGE_TEST_NO_RAW_IO", hook) && hook == "1";
#endif
  rawIoOffForTest() = rawIoOff;
  if (rawIoOff) {
    plugin::log(plugin::LogLevel::warning, "TEST HOOK BITOSCOPE_SIGROK_BRIDGE_TEST_NO_RAW_IO is set: WinUSB RAW_IO is "
                "NOT switched on for devices' sample endpoints, and their captures will lose samples");
  }
  bool ok = true;
  for (const ShimEndpoint& one : shimEndpoints(driverTable())) {
    if (bridge_usb_watch_endpoint(one.vendorId, one.productId, one.endpoint, rawIoOff ? 0 : 1) != 0) {
      plugin::log(plugin::LogLevel::error, "USB shim refused endpoint 0x{:02x} of {:04x}:{:04x}: captures of that "
                  "device will lose samples or fail", one.endpoint, one.vendorId, one.productId);
      ok = false;
    }
  }
  return ok;
}

std::string lastSigrokError() {
  LastError& last = lastError();
  std::lock_guard lock(last.mutex);
  return last.text;
}

void clearLastSigrokError() {
  LastError& last = lastError();
  std::lock_guard lock(last.mutex);
  last.text[0] = '\0';
}

namespace {

constexpr int kLevelOfWatchedLines = SR_LOG_INFO;

}

SigrokLineWatch::SigrokLineWatch(const char* line) {
  if (line == nullptr) {
    return;
  }
  previousLevel_ = sr_log_loglevel_get();
  {
    ActiveLineWatch& watch = activeLineWatch();
    std::lock_guard lock(watch.mutex);
    if (watch.line != nullptr) {
      return;
    }
    watch.line = line;
    watch.seen = false;
    watch.chosenLevel = previousLevel_;
  }
  watching_ = true;
  if (previousLevel_ < kLevelOfWatchedLines) {
    sr_log_loglevel_set(kLevelOfWatchedLines);
  }
}

SigrokLineWatch::~SigrokLineWatch() {
  if (!watching_) {
    return;
  }
  if (previousLevel_ < kLevelOfWatchedLines) {
    sr_log_loglevel_set(previousLevel_);
  }
  ActiveLineWatch& watch = activeLineWatch();
  std::lock_guard lock(watch.mutex);
  watch.line = nullptr;
}

bool SigrokLineWatch::seen() const {
  if (!watching_) {
    return false;
  }
  ActiveLineWatch& watch = activeLineWatch();
  std::lock_guard lock(watch.mutex);
  return watch.seen;
}

}
