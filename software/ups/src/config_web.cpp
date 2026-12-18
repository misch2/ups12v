#include "config_web.h"

#include <ArduinoJson.h>
#include <device_network_config.h>

#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

namespace ConfigWeb {
enum class Tab { IDENTITY, SERVICES, WIFI, BATTERY, POWER, TEMPERATURE, MAINTENANCE };

namespace {
bool webFirmwareInstallSupported(const Hardware::Profile& hardware) { return hardware.mcu() == Hardware::MCU::ESP32_C3; }

struct SettingsTab {
  Tab id;
  const char* path;
  const char* title;
  const char* saveLabel;
  constexpr SettingsTab(Tab id, const char* path, const char* title, const char* saveLabel = nullptr)
      : id(id), path(path), title(title), saveLabel(saveLabel) {}
};
constexpr SettingsTab kTabs[] = {
    {Tab::IDENTITY, "/", "Identity", "Save identity"},
    {Tab::SERVICES, "/settings/services", "MQTT and Syslog", "Save services"},
    {Tab::WIFI, "/settings/wifi", "Wi-Fi"},
    {Tab::BATTERY, "/settings/battery", "Battery and charging", "Save battery and charging"},
    {Tab::POWER, "/settings/power", "Input and output", "Save input and output"},
    {Tab::TEMPERATURE, "/settings/temperature", "Temperature sensor", "Save temperature sensor"},
    {Tab::MAINTENANCE, "/settings/maintenance", "Maintenance"},
};
const SettingsTab* findTab(const std::string& path) {
  for (const auto& tab : kTabs) {
    if (path == tab.path) {
      return &tab;
    }
  }
  return nullptr;
}

enum class Type { TEXT, INTEGER, REAL, BOOLEAN, PROFILE, BACKUP };
enum class Scope { ALL, PMID, V4 };
struct Field {
  const char* key;
  const char* label;
  Type type;
  Tab tab;
  Scope scope;
  Field(const char* key, const char* label, Type type, Tab tab, Scope scope = Scope::ALL)
      : key(key), label(label), type(type), tab(tab), scope(scope) {}
};
const Field kFields[] = {
    {"network.mqtt.haDeviceName", "Device ID (fixed after commissioning)", Type::TEXT, Tab::IDENTITY},
    {"network.syslog.myHostname", "Syslog device name", Type::TEXT, Tab::IDENTITY},
    {"network.syslog.myAppname", "Syslog application name", Type::TEXT, Tab::IDENTITY},
    {"network.mqtt.serverHostname", "MQTT server", Type::TEXT, Tab::SERVICES},
    {"network.mqtt.serverPort", "MQTT port", Type::INTEGER, Tab::SERVICES},
    {"network.syslog.serverHostname", "Syslog server", Type::TEXT, Tab::SERVICES},
    {"network.syslog.serverPort", "Syslog port", Type::INTEGER, Tab::SERVICES},
    {"battery.cell.name", "Cell description", Type::TEXT, Tab::BATTERY},
    {"battery.pack.capacity_mAh", "Pack capacity (mAh)", Type::INTEGER, Tab::BATTERY},
    {"battery.pack.maxChargeCurrent_mA", "Battery charge-current ceiling (mA; 0 inhibits charging)", Type::INTEGER, Tab::BATTERY},
    {"battery.cell.approx80PercentCapacity_mV", "Approx. 80% target (mV per cell)", Type::INTEGER, Tab::BATTERY},
    {"battery.cell.approx20PercentCapacityUnderMaxLoad_mV", "Low-battery warning under load (mV per cell; 0 unspecified)", Type::INTEGER, Tab::BATTERY},
    {"battery.cell.overrideLimits.stopCell_mV", "Stop diagnostic tests below (mV per cell)", Type::INTEGER, Tab::BATTERY},
    {"battery.cell.overrideLimits.startCell_mV", "Allow diagnostic tests above (mV per cell)", Type::INTEGER, Tab::BATTERY},
    {"power.charger.chargeProfile.mode", "Charge profile", Type::PROFILE, Tab::BATTERY},
    {"power.charger.chargeProfile.fullCell_mV", "Full-charge target (mV per cell)", Type::INTEGER, Tab::BATTERY},
    {"power.charger.chargeProfile.rechargeOffset_mV", "Recharge offset (mV per pack; 0 preserves IC value)", Type::INTEGER, Tab::BATTERY},
    {"power.charger.ICHG_mA", "Requested charge current (mA; capped by battery ceiling)", Type::INTEGER, Tab::BATTERY},
    {"power.charger.minCellVoltage_mV", "Battery-percent estimate: empty (mV per cell)", Type::INTEGER, Tab::BATTERY},
    {"power.charger.maxCellVoltage_mV", "Battery-percent estimate: full (mV per cell)", Type::INTEGER, Tab::BATTERY},
    {"power.charger.vbatChgEnableIfCellBelow_mV", "Legacy: enable charging below (mV per cell)", Type::INTEGER, Tab::BATTERY},
    {"power.charger.vbatChgDisableIfCellAbove_mV", "Legacy: disable charging above (mV per cell)", Type::INTEGER, Tab::BATTERY},
    {"power.input.IINDPM_mA", "Input current limit (mA; 0 preserves IC value)", Type::INTEGER, Tab::POWER},
    {"power.input.VINDPM_mV", "Input voltage DPM threshold (mV; 0 preserves IC value)", Type::INTEGER, Tab::POWER},
    {"power.input.retryUnqualifiedAdapter", "Retry unqualified input detection", Type::BOOLEAN, Tab::POWER, Scope::V4},
    {"power.input.VBUSBackupPercentage", "Backup trigger (% of configured output voltage)", Type::BACKUP, Tab::POWER, Scope::PMID},
    {"power.output.VOTG_mV", "Output voltage (mV; 0 preserves IC value)", Type::INTEGER, Tab::POWER, Scope::PMID},
    {"power.output.IOTG_mA", "Output current (mA; 0 preserves IC value)", Type::INTEGER, Tab::POWER, Scope::PMID},
    {"ACRecoveryPeriodSeconds", "Input recovery delay (seconds)", Type::INTEGER, Tab::POWER, Scope::PMID},
    {"temperatureSensor.resistance_25degC", "NTC resistance at 25 C (ohms)", Type::REAL, Tab::TEMPERATURE},
    {"temperatureSensor.beta", "NTC beta (K)", Type::REAL, Tab::TEMPERATURE},
};
bool applicable(const Field& field, const Hardware::Profile& hardware) {
  return field.scope == Scope::ALL || (field.scope == Scope::V4 && hardware.version == Hardware::Version::V4_0) ||
         (field.scope == Scope::PMID && hardware.powerPath() == Hardware::PowerPath::PMID_WITH_SWITCHOVER);
}
std::string escape(const std::string& text) {
  std::string result;
  for (unsigned char c : text) {
    switch (c) {
      case '&': result += "&amp;"; break;
      case '<': result += "&lt;"; break;
      case '>': result += "&gt;"; break;
      case '"': result += "&quot;"; break;
      case '\'': result += "&#39;"; break;
      default: if (c >= 32 || c == '\n' || c == '\t') result += static_cast<char>(c);
    }
  }
  return result;
}
int hex(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
bool decode(const std::string& source, std::string& target) {
  for (size_t i = 0; i < source.size(); ++i) {
    char c = source[i];
    if (c == '+') c = ' ';
    else if (c == '%') {
      if (i + 2 >= source.size() || hex(source[i + 1]) < 0 || hex(source[i + 2]) < 0) return false;
      c = static_cast<char>(hex(source[i + 1]) * 16 + hex(source[i + 2]));
      i += 2;
    }
    if (!c) return false;
    target += c;
  }
  return true;
}
struct Form {
  std::vector<std::pair<std::string, std::string>> values;
  const std::string* find(const std::string& name) const {
    for (const auto& field : values) if (field.first == name) return &field.second;
    return nullptr;
  }
  bool parse(const std::string& body) {
    if (body.empty() || body.size() > kMaxBody) return false;
    size_t start = 0;
    while (start < body.size()) {
      const auto end = body.find('&', start);
      const auto pair = body.substr(start, end == std::string::npos ? end : end - start);
      const auto equal = pair.find('=');
      if (equal == std::string::npos) return false;
      std::string key, value;
      if (!decode(pair.substr(0, equal), key) || !decode(pair.substr(equal + 1), value) || key.empty() || key.size() > 96 ||
          value.size() > Settings::kMaxRecordBytes || find(key) || values.size() >= 48) return false;
      values.emplace_back(std::move(key), std::move(value));
      if (end == std::string::npos) break;
      start = end + 1;
      if (start == body.size()) return false;
    }
    return true;
  }
};
bool integer(const std::string& text, int& value) {
  if (text.empty() || text.find_first_not_of("-0123456789") != std::string::npos) return false;
  errno = 0;
  char* end;
  const long result = std::strtol(text.c_str(), &end, 10);
  if (errno || *end || result < INT_MIN || result > INT_MAX) return false;
  value = static_cast<int>(result);
  return true;
}
bool setValue(JsonVariant value, Type type, const std::string& text) {
  if (type == Type::TEXT) return value.set(text);
  if (type == Type::REAL) {
    errno = 0;
    char* end;
    const double number = std::strtod(text.c_str(), &end);
    return !text.empty() && !errno && !*end && std::isfinite(number) && value.set(number);
  }
  int number;
  if (!integer(text, number)) return false;
  if (type == Type::BOOLEAN) return (number == 0 || number == 1) && value.set(number == 1);
  return value.set(number);
}
std::string errorText(const Settings::Result& result) {
  return std::string(Settings::statusName(result.status)) + (result.detail ? std::string(": ") + result.detail : "");
}
bool copyCredentials(const RuntimeSettings& source, RuntimeSettings& candidate) {
  candidate.network.mqtt.user = source.network.mqtt.user;
  candidate.network.mqtt.password = source.network.mqtt.password;
  return candidate.network.mqtt.user.length() == source.network.mqtt.user.length() &&
         candidate.network.mqtt.password.length() == source.network.mqtt.password.length();
}

bool updateSecret(const Form& form, const char* key, const char* clearKey, String& target) {
  using DeviceNetwork::CredentialEdit;
  const auto value = form.find(key), clear = form.find(clearKey);
  if (clear && *clear != "1") {
    return false;
  }
  const auto edit = DeviceNetwork::credentialEdit(value ? value->c_str() : nullptr, clear != nullptr);
  if (edit == CredentialEdit::INVALID) {
    return false;
  }
  if (edit == CredentialEdit::CLEAR) {
    target = "";
  } else if (edit == CredentialEdit::REPLACE) {
    target = value->c_str();
    if (target.length() != value->size()) {
      return false;
    }
  }
  return true;
}

std::string hidden(const std::string& token, uint32_t revision) {
  return "<input type=hidden name=token value=\"" + escape(token) + "\"><input type=hidden name=revision value=\"" +
         std::to_string(revision) + "\">";
}
const char* stateName(Settings::ApplyState state) {
  switch (state) {
    case Settings::ApplyState::APPLIED: return "Applied and verified";
    case Settings::ApplyState::PENDING: return "Pending verification";
    case Settings::ApplyState::DEFERRED: return "Waiting for suitable charger/input state";
    case Settings::ApplyState::FAILED: return "Application failed; retry pending";
    default: return "Not commissioned; restart required after setup";
  }
}
}  // namespace

const RuntimeSettings& Controller::desired() const {
  return settings.status().desiredRevision ? settings.desired() : defaults;
}

namespace {
bool renderSettings(std::string& html, const SettingsTab& tab, const std::string& controls, const RuntimeSettings& desired,
                    const Hardware::Profile& hardware, bool commissioned) {
  html += std::string("<section><h2>") + tab.title + "</h2>";
  std::string exported;
  const auto encoded = Settings::encodeExport(desired, hardware, exported);
  if (!encoded.ok()) {
    html += "<p>Cannot display settings: " + escape(errorText(encoded)) + "</p></section>";
    return false;
  }
  JsonDocument document;
  if (deserializeJson(document, exported)) {
    html += "<p>Cannot display settings.</p></section>";
    return false;
  }
  const auto values = document["settings"].as<JsonObjectConst>();
  html += "<form method=post action=/save>" + controls;
  if (tab.id == Tab::IDENTITY) html += "<p>Customize display names in Home Assistant. Saved identity settings take effect after restart.</p>";
  if (tab.id == Tab::SERVICES) html += "<p>Saved service settings take effect after restart.</p>";
  if (tab.id == Tab::BATTERY)
    html += "<p>The 80% target is a cell-voltage preset. Legacy uses voltage thresholds and leaves VREG unchanged. "
            "Managed profiles use the charger's termination and recharge settings.</p>";
  html += "<div class=fields>";
  for (const auto& field : kFields) {
    if (field.tab != tab.id || !applicable(field, hardware)) continue;
    const auto value = values[field.key];
    html += "<label>" + escape(field.label);
    const std::string name = " name=\"" + std::string(field.key) + "\"";
    if (field.type == Type::BOOLEAN || field.type == Type::PROFILE || field.type == Type::BACKUP) {
      html += "<select" + name + ">";
      const int count = field.type == Type::BOOLEAN ? 2 : field.type == Type::PROFILE ? 3 : 4;
      const int selected = field.type == Type::BOOLEAN ? static_cast<int>(value.as<bool>()) : value.as<int>();
      for (int i = 0; i < count; ++i) {
        const char* profiles[] = {"Legacy", "Full", "Approx. 80%"};
        const std::string label = field.type == Type::BOOLEAN ? (i ? "Yes" : "No") :
                                  field.type == Type::PROFILE ? profiles[i] : std::to_string(40 + i * 20) + "%";
        html += "<option value=\"" + std::to_string(i) + "\"" + (i == selected ? " selected" : "") + ">" + label + "</option>";
      }
      html += "</select>";
    } else {
      std::string text;
      if (field.type == Type::TEXT) text = value.as<const char*>() ? value.as<const char*>() : "";
      else serializeJson(value, text);
      const bool identity = std::strcmp(field.key, "network.mqtt.haDeviceName") == 0;
      if (identity && !commissioned) text.clear();
      html += "<input" + name + " type=" + (field.type == Type::TEXT ? "text" : "number") +
              (field.type == Type::REAL ? " step=any" : "") + " value=\"" + escape(text) + "\"" +
              (identity ? (commissioned ? " readonly" : " required maxlength=31") : "") + ">";
    }
    html += "</label>";
  }
  html += "</div>";
  if (tab.id == Tab::SERVICES) {
    html += "<div class=fields>"
            "<div><label>New MQTT username<input name=mqtt_user autocomplete=off></label>"
            "<label><input type=checkbox name=clear_mqtt_user value=1> Clear MQTT username</label></div>"
            "<div><label>New MQTT password<input type=password name=mqtt_password autocomplete=new-password></label>"
            "<label><input type=checkbox name=clear_mqtt_password value=1> Clear MQTT password</label></div>"
            "</div><small>Blank credentials keep the saved values. Use Clear to remove a value.</small>";
  }
  html += std::string("<button>") + tab.saveLabel + "</button></form></section>";
  return true;
}

void renderWifi(std::string& html, const std::string& controls, Settings::WifiStore& wifi) {
  Settings::WifiCredentials current, pending;
  const auto currentResult = wifi.current(current), pendingResult = wifi.pending(pending);
  html += "<section><h2>Wi-Fi</h2><p>Current saved network: " + escape(currentResult.ok() ? current.ssid : "unavailable") + "</p>";
  if (pendingResult.ok()) html += "<p>Staged network: " + escape(pending.ssid) + "; restart required.</p>";
  else if (pendingResult.status != Settings::Status::MISSING) html += "<p>Staged Wi-Fi cannot be read: " + escape(errorText(pendingResult)) + "</p>";
  html += "<p>Wi-Fi is saved separately. Changes take effect on restart. If Wi-Fi is unavailable for two minutes, "
          "the protected recovery AP starts automatically.</p><form method=post action=/wifi>" + controls +
          "<label>Network name (SSID)<input name=ssid maxlength=32 required value=\"" + escape(pendingResult.ok() ? pending.ssid : current.ssid) +
          "\"></label><label>New Wi-Fi password<input type=password name=wifi_password maxlength=64 autocomplete=new-password></label>"
          "<label><input type=checkbox name=clear_wifi_password value=1> Clear password for an open network</label>"
          "<small>Blank keeps the staged password, or the current password when no change is staged.</small><button>Stage Wi-Fi change</button></form>";
  if (pendingResult.ok()) html += "<form method=post action=/wifi/cancel>" + controls + "<button>Cancel staged Wi-Fi change</button></form>";
  html += "</section>";
}

void renderMaintenance(std::string& html, const std::string& controls, const Recovery::Manager* recovery) {
  html += "<section><h2>Import and export</h2><p><a href=/export>Export settings</a></p><p>Paste an exported JSON record to restore settings. "
          "Wi-Fi and MQTT credentials stay on the device.</p><form method=post action=/import>" + controls +
          "<label>Settings JSON<textarea name=settings_json rows=7 maxlength=8192 required></textarea></label><button>Import and save</button></form>"
          "</section>";
  if (recovery) {
    html += "<section><h2>Setup and recovery</h2>";
    if (recovery->available()) {
      html += "<p>AP name: <strong>" + escape(recovery->ssid()) + "</strong><br>AP password: <strong>" +
              escape(recovery->password()) + "</strong><br>Address: <a href=http://192.168.4.1/>http://192.168.4.1/</a><br>Status: " +
              (recovery->active() ? "active" : "off") + "</p>";
      if (recovery->failed()) html += "<p>AP operation failed; retry pending.</p>";
      html += "<p>Keep the AP password for offline recovery. Automatic fallback closes after Wi-Fi returns; manual recovery stays on until stopped. "
              "Setup stays available until commissioning and Wi-Fi are saved and the device restarts.</p>"
              "<form method=post action=/recovery/start>" + controls + "<button>Start recovery AP</button></form>"
              "<form method=post action=/recovery/stop>" + controls + "<button>Stop manual recovery AP</button></form>";
    } else html += "<p>Protected recovery unavailable. Check USB serial for the storage error.</p>";
    html += "<details><summary>Reset options</summary><p>Forget Wi-Fi clears saved/staged Wi-Fi only. Device ID, MQTT and operating settings stay. "
            "Type FORGET WIFI to confirm.</p><form method=post action=/wifi/reset>" + controls +
            "<label>Confirmation<input name=confirmation required autocomplete=off></label><button>Forget Wi-Fi and restart</button></form>"
            "<p>Full settings reset removes operating settings, MQTT credentials, the device ID and Wi-Fi. The recovery AP password is kept. "
            "Charging stays inhibited until configured again. Existing HA entities are not deleted. Type RESET SETTINGS to confirm.</p>"
            "<form method=post action=/settings/reset>" + controls +
            "<label>Confirmation<input name=confirmation required autocomplete=off></label><button>Reset settings and restart</button></form>"
            "</details></section>";
  }
}
}  // namespace

Response Controller::page(Observation observation, Tab selected, int code, const std::string& message) {
  Response response;
  response.code = code;
  auto& html = response.body;
  html = "<!doctype html><html lang=en><meta charset=utf-8><meta name=viewport content=\"width=device-width,initial-scale=1\">"
         "<title>UPS configuration</title><style>body{font:16px system-ui;max-width:960px;margin:2rem auto;padding:0 1rem;color:#182537;"
         "background:#ecf2f3}main section{background:white;border:1px solid #c1cfd5;border-radius:8px;margin:1rem 0;padding:1rem}"
         "h2{margin:0 0 .75rem}label{display:block;margin:.65rem 0}input:not([type=checkbox]),select,textarea{display:block;box-sizing:"
         "border-box;width:100%;padding:.5rem;margin-top:.3rem;font:inherit;border:1px solid #788c99;border-radius:4px}"
         ".fields{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(100%,14rem),1fr));gap:0 1rem}"
         "nav{display:flex;flex-wrap:wrap;gap:.4rem}nav a,button{padding:.5rem .75rem;border:1px solid #788c99;border-radius:5px}"
         "a{color:#155658}nav a[aria-current],button{color:white;background:#155658;font-weight:650}nav a[aria-current]{text-decoration:none}"
         "button{font:inherit;font-weight:650;cursor:pointer;margin-top:.45rem}"
         "p{line-height:1.5}.notice{padding:1rem;border-left:4px solid #155658;background:#dcebed}small{display:block;margin:.5rem 0}"
         "</style><h1>UPS configuration</h1>";
  const SettingsTab* active = &kTabs[0];
  html += "<nav aria-label=\"Settings\">";
  for (const auto& tab : kTabs) {
    html += std::string("<a href=\"") + tab.path + "\"";
    if (tab.id == selected) {
      active = &tab;
      html += " aria-current=\"page\"";
    }
    html += std::string(">") + tab.title + "</a>";
  }
  html += "<a href=/firmware>Firmware updates</a></nav><main>";
  if (!message.empty()) html += "<p class=notice role=status>" + escape(message) + "</p>";
  const auto& status = settings.status();
  html += "<p>Hardware " + escape(hardware.versionName()) + " · " +
          (hardware.mcu() == Hardware::MCU::ESP32_C3 ? "ESP32-C3" : "ESP32") + " · " +
          (hardware.powerPath() == Hardware::PowerPath::VSYS_UNINTERRUPTED ? "SYS power path" : "PMID switchover") +
          "<br>Charger: " + (observation.chargerReady ? "ready" : "unavailable") + " · Cells: " +
          (observation.cells > 0 ? std::to_string(observation.cells) : "unavailable") + " (read-only)</p>";
  html += std::string("<p>Power settings: ") + stateName(status.powerState);
  if (status.detail) html += "<br>" + escape(status.detail);
  if (status.inputClamped) html += "<br>External input limit: " + std::to_string(status.actualInput_mA) + " mA";
  html += std::string("<br>Network settings: ") + (status.restartRequired ? "saved; restart required" : "active") + "</p>";
  html += std::string("<p><a href=\"") + active->path + "\">Refresh status</a></p>";
  const auto controls = hidden(token, status.desiredRevision);
  const auto tabControl = std::string("<input type=hidden name=tab value=\"") + active->path + "\">";
  const bool commissioned = status.desiredRevision != 0;
  if (active->saveLabel) {
    if (commissioned || selected == Tab::IDENTITY) {
      if (!renderSettings(html, *active, controls + tabControl, desired(), hardware, commissioned)) response.code = 503;
    } else {
      html += std::string("<section><h2>") + active->title + "</h2><p>Save the device ID on the <a href=/>Identity tab</a> first.</p></section>";
    }
  } else if (selected == Tab::WIFI) {
    renderWifi(html, controls, wifi);
  } else {
    renderMaintenance(html, controls, recovery);
  }
  html += "<section><h2>Apply changes</h2><form method=post action=/restart>" + controls + tabControl +
          "<p>Restart activates saved service settings and any staged Wi-Fi change. Reopen this page at the device's network address.</p>"
          "<button>Restart device</button></form></section></main></html>";
  return response;
}

Response Controller::firmwarePage(int code, const std::string& message) {
  Response response;
  response.code = code;
  const bool starting = code == 202 || pendingAction == DeviceAction::INSTALL_FIRMWARE;
  constexpr auto pageHead = "<!doctype html><html><head><meta charset=utf-8><title>UPS firmware</title>";
  constexpr auto refresh = "<meta http-equiv=refresh content=\"1;url=/firmware\">";
  constexpr auto navigation = "</head><body><h1>Firmware updates</h1><p><a href=/>Configuration</a> · <a href=/firmware>Refresh status</a></p>";
  if (!starting && firmware && firmware->installing()) {
    // Keep repeated GETs small and use a fallible allocation while the worker holds TLS RAM.
    char page[640];
    char download[180] = "<p>Connecting to the firmware server and checking the image header.</p>";
    const auto& progress = firmware->downloadProgress();
    if (progress.bytes && progress.total) {
      const auto percent = uint64_t(progress.bytes) * 100 / progress.total;
      std::snprintf(download, sizeof(download),
                    "<p>Download <progress aria-label=\"Firmware download\" value=%u max=%u></progress> %u%% (%u/%u bytes)</p>",
                    unsigned(progress.bytes), unsigned(progress.total), unsigned(percent), unsigned(progress.bytes), unsigned(progress.total));
    }
    const int size = std::snprintf(page, sizeof(page), "%s%s%s<p>Installed: <strong>%s</strong><br>Hardware: %s<br>Status: installing</p>%s</body></html>",
                                   pageHead, refresh, navigation, firmware->installedVersion(), hardware.versionName(), download);
    if (size < 0 || size_t(size) >= sizeof(page) || !response.bufferedBody.concat(page, size)) response.code = 503;
    return response;
  }
  auto& html = response.body;
  const bool active = starting || (firmware && firmware->reserved());
  html = pageHead;
  if (active) {
    html += refresh;
  } else if (firmware && (firmware->checkPending() || firmware->state() == FirmwareUpdate::State::CHECKING)) {
    html += "<meta http-equiv=refresh content=\"3;url=/firmware\">";
  }
  html += navigation;
  if (!message.empty()) html += "<p role=status>" + escape(message) + "</p>";
  if (!firmware || !firmwareControl) {
    html += "<p>Updater unavailable.</p></body></html>";
    return response;
  }
  html += "<p>Installed: <strong>" + escape(firmware->installedVersion()) + "</strong><br>Hardware: " + escape(hardware.versionName()) +
          "<br>Status: " + (starting ? "starting installation" : FirmwareUpdate::stateName(firmware->state())) + "</p>";
  if (active) {
    if (firmware->state() == FirmwareUpdate::State::INSTALL_QUEUED) {
      html += "<form method=post action=/firmware/cancel>" + hidden(token, settings.status().desiredRevision) +
              "<button>Cancel queued installation</button></form>";
    }
    html += "</body></html>";
    return response;
  }
  if (firmware->error() != FirmwareUpdate::Error::NONE) html += std::string("<p>Update error: ") + FirmwareUpdate::errorName(firmware->error()) + "</p>";
  if (firmware->error() == FirmwareUpdate::Error::NETWORK) {
    const auto& network = firmware->networkDiagnostics();
    html += std::string("<p>Network stage: ") + FirmwareUpdate::networkStageName(network.stage) + "; HTTP " + std::to_string(network.httpStatus) +
            "; redirects " + std::to_string(network.redirects) + "; SDK " + std::to_string(network.sdkError) + "; TLS " + std::to_string(network.tlsError) +
            "; verify " + std::to_string(network.verifyFlags) + "</p>";
  } else if (firmware->error() == FirmwareUpdate::Error::FLASH) {
    const auto& flash = firmware->flashDiagnostics();
    html += std::string("<p>Flash stage: ") + FirmwareUpdate::flashStageName(flash.stage) + "; SDK " + std::to_string(flash.sdkError) +
            "; bytes accepted " + std::to_string(flash.bytesAccepted) + "</p>";
  }
  if (firmware->commandError() != FirmwareUpdate::Error::NONE)
    html += std::string("<p>Last request: ") + FirmwareUpdate::errorName(firmware->commandError()) + "</p>";
  if (firmware->hasOffer()) {
    const auto& offer = firmware->offer();
    html += "<p>Latest checked release: <strong>" + escape(offer.version) + "</strong><br>" + escape(offer.summary) + "<br><a href=\"" +
            escape(offer.releaseUrl) + "\">Release notes</a></p>";
  } else
    html += "<p>No release has been verified yet.</p>";
  if (!actionPending()) {
    const auto controls = hidden(token, settings.status().desiredRevision);
    html += "<form method=post action=/firmware/check>" + controls + "<button>Check for updates</button></form>";
    if (!webFirmwareInstallSupported(hardware)) {
      html += "<p>Web installation is disabled on ESP32. Use ArduinoOTA to install firmware.</p>";
    } else if (firmware->available()) {
      html += "<p>Installing restarts the UPS controller. Saved settings are kept.</p><form method=post action=/firmware/install>" + controls +
              "<input type=hidden name=version value=\"" + escape(firmware->offer().version) + "\"><button>Install " + escape(firmware->offer().version) +
              "</button></form>";
    }
  }
  html += "</body></html>";
  return response;
}

Response Controller::handle(const Request& request, const std::string& hostname, const std::string& ip, Observation observation) {
  std::string host = request.host;
  std::string normalizedName = hostname;
  for (auto& c : normalizedName)
    if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
  if (host.size() > 3 && host.compare(host.size() - 3, 3, ":80") == 0) host.resize(host.size() - 3);
  if (host != ip && host != normalizedName && host != normalizedName + ".local") {
    Response rejected;
    rejected.code = 403;
    rejected.body = "Use the device IP address or hostname.";
    return rejected;
  }
  if (token.size() != 32) {
    Response unavailable;
    unavailable.code = 503;
    unavailable.body = "Configuration unavailable.";
    return unavailable;
  }
  Tab selected = Tab::IDENTITY;
  const auto reply = [&](int code, const std::string& message) { return page(observation, selected, code, message); };
  if (request.method == "GET") {
    if (request.path == "/firmware") return firmwarePage();
    if (request.path == "/firmware/status" && firmware) {
      Response response;
      response.bufferedBody = FirmwareUpdate::stateJson(*firmware);
      if (response.bufferedBody.length()) {
        response.contentType = "application/json";
      } else {
        response.code = 503;
        response.contentType = "text/plain";
      }
      return response;
    }
    if (const auto* tab = findTab(request.path)) return page(observation, tab->id);
    if (request.path == "/export") {
      selected = Tab::MAINTENANCE;
      Response response;
      const auto result = Settings::encodeExport(desired(), hardware, response.body);
      if (!result.ok()) return reply(503, errorText(result));
      response.contentType = "application/json";
      response.attachment = true;
      return response;
    }
    return reply(404, "Page not found.");
  }
  if (request.method != "POST") return reply(405, "Use the configuration forms.");
  if (request.path == "/wifi" || request.path == "/wifi/cancel") selected = Tab::WIFI;
  if (request.path == "/import" || request.path == "/wifi/reset" || request.path == "/settings/reset" ||
      request.path == "/recovery/start" || request.path == "/recovery/stop")
    selected = Tab::MAINTENANCE;
  if ((!request.origin.empty() && request.origin != "http://" + request.host) || request.fetchSite == "cross-site") {
    return reply(403, "Cross-site submission rejected.");
  }
  const auto semicolon = request.contentType.find(';');
  if (request.contentType.substr(0, semicolon) != "application/x-www-form-urlencoded") return reply(415, "Unsupported form encoding.");
  Form form;
  if (!form.parse(request.body)) return reply(400, "Malformed or oversized form.");
  const SettingsTab* section = nullptr;
  const auto* tabPath = form.find("tab");
  if (tabPath && (request.path == "/save" || request.path == "/restart")) {
    section = findTab(*tabPath);
    if (!section || (request.path == "/save" && !section->saveLabel)) return reply(400, "Unknown settings tab.");
    selected = section->id;
  }
  const auto submittedToken = form.find("token"), revision = form.find("revision");
  if (!submittedToken || *submittedToken != token) return reply(403, "Request token expired or missing. Reload this page.");
  if (!revision || *revision != std::to_string(settings.status().desiredRevision)) return reply(409, "Settings changed. Reload before saving.");
  const bool firmwarePath = request.path.compare(0, 10, "/firmware/") == 0;
  if (writesLocked && request.path != "/firmware/cancel")
    return reply(423, "Firmware installation is in progress. Changes and restarts are temporarily unavailable.");
  if (restarting || pendingAction != DeviceAction::NONE) return reply(409, "Device action already scheduled.");
  if (firmwarePath) {
    if (!firmware || !firmwareControl) return firmwarePage(503, "Updater unavailable.");
    for (const auto& entry : form.values)
      if (entry.first != "token" && entry.first != "revision" && !(request.path == "/firmware/install" && entry.first == "version"))
        return firmwarePage(400, "Unknown firmware form field.");
    FirmwareUpdate::Error result;
    if (request.path == "/firmware/check")
      result = firmwareControl->requestCheck();
    else if (request.path == "/firmware/cancel")
      result = firmwareControl->cancel();
    else if (request.path == "/firmware/install") {
      if (!webFirmwareInstallSupported(hardware)) return firmwarePage(403);
      const auto version = form.find("version");
      if (!version || version->size() >= 24 || version->find('\0') != std::string::npos) return firmwarePage(400, "Invalid release version.");
      result = firmwareControl->validateInstall(version->c_str());
      if (result == FirmwareUpdate::Error::NONE) {
        auto response = firmwarePage(202, "Installation request accepted. Status refreshes automatically.");
        response.action = DeviceAction::INSTALL_FIRMWARE;
        response.actionValue = *version;
        return response;
      }
    } else
      return firmwarePage(404, "Page not found.");
    firmware->recordCommandResult(result);
    const auto message = result == FirmwareUpdate::Error::NONE
                             ? (request.path == "/firmware/check" ? "Update check requested." : "Queued installation cancelled.")
                             : FirmwareUpdate::errorName(result);
    return firmwarePage(result == FirmwareUpdate::Error::NONE ? 200 : 409, message);
  }
  for (const auto& entry : form.values) {
    if (entry.first == "token" || entry.first == "revision" || (section && entry.first == "tab")) continue;
    bool allowed = false;
    if (request.path == "/save") {
      if (!section || selected == Tab::SERVICES)
        allowed = entry.first == "mqtt_user" || entry.first == "mqtt_password" || entry.first == "clear_mqtt_user" || entry.first == "clear_mqtt_password";
      for (const auto& field : kFields)
        if (entry.first == field.key && (!section || field.tab == selected) && applicable(field, hardware)) allowed = true;
    } else if (request.path == "/import")
      allowed = entry.first == "settings_json";
    else if (request.path == "/wifi")
      allowed = entry.first == "ssid" || entry.first == "wifi_password" || entry.first == "clear_wifi_password";
    else if (request.path == "/wifi/reset" || request.path == "/settings/reset")
      allowed = entry.first == "confirmation";
    if (!allowed) return reply(400, "Unknown or inapplicable form field.");
  }
  if (request.path == "/restart") {
    Response response = reply(200, "Restart requested. This page will disconnect; reconnect using the device hostname or new IP address.");
    response.restart = true;
    return response;
  }
  if (request.path == "/recovery/start" || request.path == "/recovery/stop" || request.path == "/wifi/reset" || request.path == "/settings/reset") {
    if (!recovery) return reply(503, "Recovery service unavailable.");
    DeviceAction action;
    if (request.path == "/recovery/start") {
      if (!recovery->available()) return reply(503, "Protected recovery unavailable; check USB serial.");
      action = DeviceAction::START_RECOVERY;
    } else if (request.path == "/recovery/stop") action = DeviceAction::STOP_RECOVERY;
    else {
      const auto confirmation = form.find("confirmation");
      const bool networkOnly = request.path == "/wifi/reset";
      if (!confirmation || *confirmation != (networkOnly ? "FORGET WIFI" : "RESET SETTINGS")) {
        return reply(400, "Enter the exact reset confirmation shown on the form.");
      }
      action = networkOnly ? DeviceAction::RESET_WIFI : DeviceAction::RESET_SETTINGS;
    }
    auto response = reply(200, "Action requested. Recovery/reset runs after this reply. Check the AP or USB serial if connectivity changes.");
    response.action = action;
    return response;
  }
  if (request.path == "/wifi/cancel") {
    const auto result = wifi.cancel();
    return reply(result.ok() ? 200 : 400, result.ok() ? "Staged Wi-Fi change cancelled." : errorText(result));
  }
  if (request.path == "/wifi") {
    Settings::WifiCredentials candidate;
    const auto pending = wifi.pending(candidate);
    const auto result = pending.status == Settings::Status::MISSING ? wifi.current(candidate) : pending;
    if (!result.ok()) return reply(400, errorText(result));
    const auto ssid = form.find("ssid"), password = form.find("wifi_password"), clear = form.find("clear_wifi_password");
    const auto edit = DeviceNetwork::credentialEdit(password ? password->c_str() : nullptr, clear != nullptr);
    if (!ssid || (clear && *clear != "1") || edit == DeviceNetwork::CredentialEdit::INVALID) {
      return reply(400, "Invalid Wi-Fi form.");
    }
    candidate.ssid = *ssid;
    if (edit == DeviceNetwork::CredentialEdit::CLEAR) {
      candidate.password.clear();
    } else if (edit == DeviceNetwork::CredentialEdit::REPLACE) {
      candidate.password = *password;
    }
    const auto staged = wifi.stage(candidate);
    return reply(staged.ok() ? 200 : 400, staged.ok() ? "Wi-Fi change saved. Restart when ready." : errorText(staged));
  }
  if (request.path != "/save" && request.path != "/import") return reply(404, "Page not found.");
  if (request.path == "/save" && section && !settings.status().desiredRevision && !form.find("network.mqtt.haDeviceName"))
    return reply(400, "Save the device ID on the Identity tab first.");
  RuntimeSettings candidate;
  if (!copyCredentials(desired(), candidate)) return reply(503, "Cannot prepare settings.");
  std::string exported;
  if (request.path == "/import") {
    const auto record = form.find("settings_json");
    if (!record) return reply(400, "Missing settings JSON.");
    exported = *record;
  } else {
    const auto result = Settings::encodeExport(desired(), hardware, exported);
    if (!result.ok()) return reply(400, errorText(result));
    JsonDocument document;
    if (deserializeJson(document, exported)) return reply(503, "Cannot prepare settings.");
    for (const auto& field : kFields) {
      const auto value = form.find(field.key);
      if (value && !setValue(document["settings"][field.key], field.type, *value)) return reply(400, std::string("Invalid value: ") + field.label);
    }
    if (document.overflowed()) return reply(503, "Cannot prepare settings.");
    exported.clear();
    serializeJson(document, exported);
  }
  const auto decoded = Settings::decodeExport(exported, hardware, candidate);
  if (!decoded.ok()) return reply(400, errorText(decoded));
  if (request.path == "/save" && (!updateSecret(form, "mqtt_user", "clear_mqtt_user", candidate.network.mqtt.user) ||
                                  !updateSecret(form, "mqtt_password", "clear_mqtt_password", candidate.network.mqtt.password))) {
    return reply(400, "Provide a new credential or select Clear, not both.");
  }
  const auto saved = settings.propose(candidate);
  if (!saved.ok()) return reply(400, errorText(saved));
  if (!section) return reply(200, "Settings saved. Power changes are queued for verification. Service changes require restart.");
  if (selected == Tab::IDENTITY || selected == Tab::SERVICES) return reply(200, "Settings saved. Restart when ready.");
  return reply(200, "Settings saved. Power changes are queued for verification.");
}

void Controller::responseSent(bool restart, uint32_t now) {
  if (!restart) return;
  restarting = true;
  restartAt = now;
}
bool Controller::restartDue(uint32_t now) const { return restarting && uint32_t(now - restartAt) >= 300; }

void Controller::responseSent(const Response& response, uint32_t now) {
  responseSent(response.restart, now);
  if (response.action == DeviceAction::NONE) return;
  pendingAction = response.action;
  if (response.action == DeviceAction::INSTALL_FIRMWARE) pendingFirmwareVersion = response.actionValue;
  actionAt = now;
}

DeviceAction Controller::takeAction(uint32_t now) {
  if (pendingAction == DeviceAction::NONE || uint32_t(now - actionAt) < 300) return DeviceAction::NONE;
  const auto action = pendingAction;
  pendingAction = DeviceAction::NONE;
  if (action == DeviceAction::INSTALL_FIRMWARE) {
    if (firmware && firmwareControl) firmware->recordCommandResult(firmwareControl->requestInstall(pendingFirmwareVersion.c_str()));
    pendingFirmwareVersion.clear();
    return DeviceAction::NONE;
  }
  return action;
}
}  // namespace ConfigWeb
