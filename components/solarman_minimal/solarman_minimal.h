#pragma once

#include "esphome/core/component.h"
#include "esphome/core/preferences.h"
#include "esphome/core/log.h"
#include "esphome/components/sensor/sensor.h"

#include <string>
#include <vector>
#include <cstdint>
#include <cmath>

namespace esphome {
namespace solarman_minimal {

static const uint16_t SOLARMAN_PORT   = 8899;
static const uint16_t DISCOVERY_PORT  = 48899;
// Bounded by a non-blocking connect plus select, not by SO_SNDTIMEO,
// which LWIP ignores for connect().
static const uint32_t CONNECT_TIMEOUT = 3000;  // ms
static const uint32_t READ_TIMEOUT    = 3000;  // ms
// ha-solarman waits 0.5 s for a reply and repeats discovery every 15 minutes.
// Both numbers carry the same lesson: a dongle that answers answers at once,
// so a long wait buys nothing and is paid for out of the main loop's budget.
static const uint32_t DISCOVERY_WAIT   = 1000;   // ms
// ...and a failed discovery must not be retried on every poll. At a 10 s
// interval that was three seconds of blocked loop out of every ten, next to a
// BLE stack that does not tolerate it.
static const uint32_t DISCOVERY_RETRY  = 300000;  // ms between failed attempts

// TCP subnet scan. Four sockets at a time, not sixteen: ESPHome sizes the LWIP
// socket pool from the components it can see in the config, and an external
// component is not among them. On the customer's build that pool is 17 sockets
// with 11 already spoken for by api, captive_portal and web_server, so a wide
// fan-out would starve them and take down the API instead of finding a dongle.
static const uint8_t  SCAN_PARALLEL = 4;
// On-demand only: the scan used to also run a few addresses per poll forever
// in the background, looking for a logger it did not have. That meant
// opening TCP connections to every host on the LAN, repeatedly, for as long
// as the device ran unconfigured - real traffic on someone else's network for
// no benefit to them. It now runs a single full sweep only when start_scan()
// is called (a button press), and a failed sweep is left for a person to
// retry rather than retried automatically.
//
// 500 ms per batch, not 250: a real dongle in the field was seen to take
// several seconds to accept a TCP connection while it was busy polling the
// inverter over RS485, and a batch that gets no response within its window
// is gone for that sweep - there is no second pass to catch it. 250 ms (the
// value a background sweep had used, where a miss just waits for the next
// cycle) let a single manual sweep walk right past a slow-to-answer logger.
// 500 ms trades a few more seconds of total sweep time (about 32 s worst
// case for a /24) for not missing the logger on the one pass that counts.
//
// A 120 ms value was tried before that and was worse still: a full sweep
// finished in ~12 s but every "open" port it reported was bogus (including
// the ESP32's own address), and the real logger was never found - the
// non-blocking connect() needs time to actually resolve (ARP plus the TCP
// handshake), and closing the socket while a handshake was still in flight
// left stale state that the next batch's select() misread as a hit.
static const uint32_t SCAN_WAIT = 500;
// Re-run discovery only after this many consecutive read failures, so a single
// dropped packet does not throw away a working IP.
static const uint8_t MAX_FAILURES = 3;

struct SolarmanPrefs {
  uint8_t ip[4];
};

struct SolarmanSerialPrefs {
  uint32_t serial;
};

class SolarmanMinimal : public PollingComponent {
 public:
  void setup() override;
  void loop() override;
  void update() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }

  void set_serial(uint32_t serial) { serial_ = serial; }
  // Called from YAML on_value when the user types the serial in the web UI
  void set_serial_from_text(const std::string &s);
  void set_host(const std::string &host);
  void set_tcp_scan(bool enabled) { tcp_scan_ = enabled; }

  // ── On-demand search, for a person who is watching ──────────────────────
  enum ScanState : uint8_t { SCAN_IDLE = 0, SCAN_RUNNING = 1,
                             SCAN_FOUND = 2, SCAN_FAILED = 3 };

  // tcp_scan_ used to gate an automatic background sweep; now it gates
  // whether a manual one is allowed to start at all, so the YAML setting
  // still means something instead of becoming dead configuration.
  //
  // In-RAM reset only - deliberately NOT forget_all(). This runs from a
  // screen touch, and forget_all()'s two synchronous NVS flushes stalled
  // LVGL's touch handling for long enough that the resumed touch looked like
  // a drag to the tileview's gesture detector, which read it as a swipe and
  // threw the person onto a different tile before they ever saw the scan
  // start. The old address and serial are kept (not flashed over) so a
  // search that finds nothing leaves a previously-working connection alone;
  // see the restore in loop() on SCAN_FAILED.
  void start_scan() {
    if (!tcp_scan_) {
      ESP_LOGW("solarman", "Search requested but tcp_scan is disabled in the config");
      return;
    }
    scan_saved_host_ = host_addr_;
    scan_saved_serial_ = serial_;
    host_override_ = false;
    host_addr_ = 0;
    serial_ = 0;
    scan_next_ = 1;
    scan_wrapped_ = false;
    scan_fast_ = true;
    scan_state_ = SCAN_RUNNING;
    ESP_LOGI("solarman", "Search started");
  }

  uint8_t scan_state() const { return scan_state_; }
  // .1 is 0%, .254 is 100% - the caller asked for it in those terms.
  uint8_t scan_percent() const {
    if (scan_next_ <= 1)
      return 0;
    uint16_t done = (uint16_t) scan_next_ - 1;
    return (uint8_t) ((done * 100u) / 253u);
  }

  // Wipe everything the component remembers: address AND serial.
  //
  // Clearing only the address is not enough to repeat a discovery test: with a
  // serial still in flash the probe goes out looking for that one logger
  // instead of adopting whatever answers, so it is a different test from the
  // one a fresh device performs. The serial cannot be removed over the air any
  // other way - NVS survives an OTA - so without this the only reset is a
  // cable and an erase.
  void forget_all() {
    clear_host();
    serial_ = 0;
    SolarmanSerialPrefs blank{};
    serial_prefs_.save(&blank);
    global_preferences->sync();
    ESP_LOGI("solarman", "Configuration forgotten - address and serial cleared");
  }
  // Emptying the address field has to actually release the address. Ignoring
  // an empty value left the override in place until the next reboot, which
  // looks exactly like the setting not working.
  void clear_host() {
    // Forget the address wherever it came from, and forget it in flash too.
    //
    // This used to return early unless host_override_ was set, so it only
    // undid a manually typed address - clearing the field did nothing at all
    // once discovery or the scan had found the logger, which is exactly when
    // someone wants to re-run the search. And the cached copy survived a
    // reboot regardless, so the search never restarted.
    host_override_ = false;
    host_addr_ = 0;
    last_discovery_ms_ = 0;
    scan_next_ = 1;
    scan_wrapped_ = false;
    if (serial_ != 0) {
      SolarmanPrefs blank{};
      prefs_.save(&blank);
      global_preferences->sync();
    }
    ESP_LOGI("solarman", "Address forgotten - discovery will start over");
  }
  std::string host_str() const;

  // ── Register model ───────────────────────────────────────────────────────
  //
  // Every sensor is a Binding: the entity plus one register definition per
  // model family. Codegen fills these from the profile tables in __init__.py,
  // so supporting another Deye family means adding a column there, not
  // touching C++.
  enum Model : int8_t {
    MODEL_AUTO = -1,
    MODEL_SINGLE_PHASE_LV = 0,  // SUN-xK-SG0xLP1, ha-solarman deye_hybrid
    MODEL_THREE_PHASE_LV = 1,   // SUN-xK-SG0xLP3, ha-solarman deye_p3
    MODEL_THREE_PHASE_HV = 2,   // SUN-xK-SG0xHP3
  };
  static const uint8_t NUM_MODELS = 3;

  enum RegType : uint8_t {
    TYPE_U16 = 0,
    TYPE_S16 = 1,
    TYPE_U32 = 2,     // two registers, LOW word first (Deye's order)
    TYPE_S32 = 3,
    TYPE_U32_BE = 4,  // two registers, HIGH word first
    TYPE_S32_BE = 5,
  };
  enum RegFlags : uint8_t {
    FLAG_SLOW = 1,         // a setting, not a measurement: refresh rarely
    FLAG_ZERO_IS_NAN = 2,  // raw 0 means "no sensor", publish NaN
    FLAG_BOOL = 4,         // publish 1 for any non-zero raw value, else 0
  };
  // What a binding also feeds, besides its own entity (if it has one).
  enum Role : uint8_t {
    ROLE_NONE = 0,
    ROLE_PV_SUM = 1,       // summed into pv_power
    ROLE_CAPACITY_AH = 2,  // battery capacity for the kWh figures
    ROLE_SOC = 3,          // state of charge for battery_remaining_energy
  };

  struct RegDef {
    uint16_t reg{0};
    uint8_t type{TYPE_U16};
    uint8_t flags{0};
    float scale{1.0f};
    float offset{0.0f};
  };
  struct Binding {
    sensor::Sensor *entity{nullptr};  // nullptr = internal input for a derived value
    uint8_t role{ROLE_NONE};
    bool has[NUM_MODELS]{false, false, false};
    RegDef def[NUM_MODELS];
    float last{NAN};
  };
  struct Block {
    uint16_t start{0};
    uint8_t count{0};
    bool slow{false};
    bool fresh{false};          // read successfully in the current poll
    uint32_t last_ok_poll{0};   // 0 = never
    std::vector<uint16_t> data;
  };

  // Codegen API. Bindings are created in order; Python tracks the index.
  void add_binding(sensor::Sensor *s, uint8_t role) {
    Binding b;
    b.entity = s;
    b.role = role;
    bindings_.push_back(b);
  }
  void set_register(uint16_t index, uint8_t model, uint16_t reg, uint8_t type, float scale,
                    float offset, uint8_t flags) {
    if (index >= bindings_.size() || model >= NUM_MODELS)
      return;
    Binding &b = bindings_[index];
    b.has[model] = true;
    b.def[model].reg = reg;
    b.def[model].type = type;
    b.def[model].scale = scale;
    b.def[model].offset = offset;
    b.def[model].flags = flags;
  }
  // ── Turning polling off and on ───────────────────────────────────────────
  //
  // Use this, not component.suspend / component.resume. Those two actions are
  // silently ignored until the component has finished setup (ESPHome checks
  // is_ready() and returns), and PollingComponent::call_setup() starts the
  // poller anyway. A template switch restores its state at setup priority
  // ~798, long before this component (AFTER_WIFI = 200) is ready - so a
  // "polling" switch restored OFF at boot suspended nothing, and the component
  // kept polling while the switch said OFF.
  //
  // set_enabled() is a plain flag that update() checks every time, so it works
  // whenever it is called - from YAML at compile time (`enabled:`), from a
  // switch restoring at boot, or from a lambda at runtime. Disabling also
  // abandons a poll in progress; enabling starts one on the next loop() pass
  // instead of waiting a whole update_interval.
  void set_enabled(bool en);
  bool is_enabled() const { return enabled_; }
  // True while enabled and the last successful read is recent: within three
  // update intervals, and never less than 30 s. This is what a failover
  // decision should look at.
  bool is_online() const;
  // Seconds since the last successful read, UINT32_MAX if there never was one.
  uint32_t seconds_since_success() const;

  void set_model(int8_t m) { model_cfg_ = m; }
  void set_max_block_size(uint8_t n) { max_block_size_ = n; }
  void set_battery_nominal_voltage(float v) { battery_nominal_voltage_ = v; }
  // Derived sensors, computed from other registers rather than read.
  void set_pv_total_power_sensor(sensor::Sensor *s) { pv_power_ = s; }
  void set_battery_capacity_energy_sensor(sensor::Sensor *s) { battery_capacity_energy_ = s; }
  void set_battery_remaining_energy_sensor(sensor::Sensor *s) { battery_remaining_energy_ = s; }
  void set_device_type_sensor(sensor::Sensor *s) { device_type_sensor_ = s; }

  // For the screen: which map is in use, and the raw device type behind it.
  const char *model_name() const;
  uint16_t device_type() const { return device_type_raw_; }

  // What the component is actually talking to, for the screen. Without this
  // a failing site gives you nothing to go on: the panel says "unreachable"
  // and you cannot tell whether it has the wrong address, no address, or the
  // right one and a dead port.
  std::string status_line() const {
    if (serial_ == 0 && host_addr_ == 0)
      return "no logger found on the network";
    std::string h = host_addr_ == 0 ? std::string("address unknown") : host_str();
    if (serial_ == 0)
      return h + "  (serial not set)";
    char b[96];
    snprintf(b, sizeof(b), "%s  sn %u", h.c_str(), (unsigned) serial_);
    std::string out(b);
    if (!last_error_.empty())
      out += std::string(1, '\n') + last_error_;
    return out;
  }

  // Why the last attempt failed, in words. This has to reach the SCREEN and
  // not just the log: on a dongle whose access point accepts one client at a
  // time, connecting a phone to read the web log disconnects the display, so
  // the panel is the only channel left.
  void note_error(const char *what, int err) {
    const char *why;
    switch (err) {
      // Plain ASCII on purpose: this string goes to LVGL labels, whose fonts
      // often carry nothing beyond the basic Latin range.
      case 111: why = "port closed"; break;       // ECONNREFUSED
      case 113: why = "host unreachable"; break;  // EHOSTUNREACH
      case 118: why = "network unreachable"; break;  // ENETUNREACH
      case 110: why = "no answer"; break;         // ETIMEDOUT
      case 0:   why = "no answer"; break;         // our own select() timeout
      case -1:  why = "bad reply"; break;         // frame arrived but did not parse
      default:  why = "error"; break;
    }
    char b[64];
    snprintf(b, sizeof(b), "%s: %s (%d)", what, why, err);
    last_error_ = b;
  }

  void clear_error() { last_error_.clear(); }

  // Reads key register ranges and logs every non-zero value. Use on unknown
  // firmware to identify the real register map before trusting the defaults.
  void scan_registers();

 protected:
  std::string last_error_;
  uint32_t serial_{0};
  uint32_t host_addr_{0};  // IPv4, network byte order; 0 = unknown
  bool host_override_{false};
  uint16_t sequence_{0};
  uint8_t consecutive_failures_{0};
  uint32_t last_discovery_ms_{0};
  bool tcp_scan_{false};
  bool scan_fast_{false};
  uint8_t scan_state_{0};
  // Whatever start_scan() had before it reset host_addr_/serial_ to zero,
  // restored in loop() if the search finds nothing.
  uint32_t scan_saved_host_{0};
  uint32_t scan_saved_serial_{0};
  uint8_t scan_next_{1};       // host octet to try next, 1..254
  bool scan_wrapped_{false};   // a full sweep has completed without a find

  // One batch's worth of state, carried across loop() calls instead of
  // living on the stack of one call. Letting a single call block until every
  // connect() in the batch resolves - up to SCAN_WAIT - starved LVGL of the
  // CPU for that whole stretch, every batch, for the entire sweep: a touch
  // during a scan was read late enough to look like a drag instead of a tap,
  // which the tileview's gesture detector took as a swipe. Spreading the same
  // SCAN_WAIT budget across many quick polls, a couple of milliseconds each,
  // fixes that without changing how long the sweep takes.
  bool scan_batch_open_{false};
  int scan_batch_fds_[SCAN_PARALLEL];
  uint32_t scan_batch_addrs_[SCAN_PARALLEL];
  int scan_batch_count_{0};
  int scan_batch_maxfd_{-1};
  int scan_batch_refused_{0};
  uint32_t scan_batch_deadline_{0};
  uint32_t scan_batch_began_{0};
  uint8_t scan_batch_first_{1};
  ESPPreferenceObject prefs_;
  ESPPreferenceObject serial_prefs_;

  std::vector<Binding> bindings_;
  std::vector<Block> blocks_;
  int8_t model_cfg_{MODEL_AUTO};  // from YAML
  int8_t model_{MODEL_AUTO};      // in use; AUTO until the first poll
  bool model_detected_{false};
  uint32_t detected_serial_{0};
  uint32_t detect_attempt_poll_{0};
  uint16_t device_type_raw_{0};
  uint8_t max_block_size_{100};
  uint32_t poll_count_{0};
  bool round_active_{false};
  bool round_any_ok_{false};
  size_t round_next_{0};
  bool enabled_{true};
  bool kick_{false};          // enabled again: poll on the next loop() pass
  uint32_t last_ok_ms_{0};    // millis() of the last successful read, 0 = never

  sensor::Sensor *pv_power_{nullptr};  // sum of PV1..PV4
  sensor::Sensor *battery_capacity_energy_{nullptr};
  sensor::Sensor *battery_remaining_energy_{nullptr};
  sensor::Sensor *device_type_sensor_{nullptr};
  float battery_nominal_voltage_{51.2f};

  bool select_model();
  void plan_blocks();
  void round_step();
  void publish_round();
  void note_failure();
  bool lookup(uint16_t reg, uint16_t &out) const;
  bool decode(const RegDef &d, float &value) const;

  bool has_host() const { return host_addr_ != 0; }
  void save_host();

  bool discover_host();
  // One batch of the sweep. Returns true only when a logger was confirmed.
  bool tcp_scan_step();
  // Does this address speak Solarman V5? Sets host_addr_ on success.
  bool verify_candidate(uint32_t addr);
  uint32_t subnet_broadcast();
  static uint32_t parse_discovery_serial(const char *reply);
  bool read_registers(uint16_t start, uint8_t count, std::vector<uint16_t> &out);
  std::vector<uint8_t> build_v5_request(uint16_t reg_start, uint8_t reg_count);
  bool parse_v5_response(const std::vector<uint8_t> &resp, uint8_t count, std::vector<uint16_t> &regs);
  // The logger's own serial, taken from any V5 frame it sends back - including
  // one that rejects our request. Offset 7, four bytes, low byte first.
  static uint32_t frame_serial(const std::vector<uint8_t> &frame);
  // Kept so a rejected reply can still be inspected after read_registers
  // returns false. Without it the only evidence of the dongle's identity is
  // discarded on the way out.
  std::vector<uint8_t> last_reply_;
  uint16_t crc16(const uint8_t *data, size_t len);
};

}  // namespace solarman_minimal
}  // namespace esphome
