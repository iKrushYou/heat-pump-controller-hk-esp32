#pragma once
#define STATUS_PIN 2
#define CONTROL_PIN 27

// How often the CN105 link is pumped (HeatPump::sync() reads a reply or sends the next info request;
// the library itself rate-limits to one request per 2 s, cycling settings/room-temp/status/...).
#define HP_PUMP_INTERVAL_MS 250

// While the unit link is down, retry this often. Each attempt blocks HomeKit for ~6 s (library connect()).
#define HP_RECONNECT_INTERVAL_MS 60000

// After a HomeKit write, wait this long for further writes (HA sends Active + RotationSpeed separately)
// before sending one combined command to the unit.
#define HK_WRITE_DEBOUNCE_MS 1000

// Give the unit this long after a write before polled state may be published to HomeKit.
#define HP_QUIET_AFTER_WRITE_MS 2000

// A write is verified against the next settings packet that arrives >= this long after it was sent.
#define HP_VERIFY_SETTLE_MS 1500
// Give up waiting for that packet after this long and count the attempt as failed.
#define HP_VERIFY_TIMEOUT_MS 12000
// Attempts (write + verify) before accepting whatever the unit reports and syncing HomeKit to it.
#define HP_WRITE_MAX_ATTEMPTS 3

// Heat pump setpoint limits (deg C) and the band reported as Heating/Cooling threshold around the setpoint in Auto.
#define HP_MIN_TEMP_C 16.0f
#define HP_MAX_TEMP_C 31.0f
#define AUTO_THRESHOLD_BAND_C 1.0f
