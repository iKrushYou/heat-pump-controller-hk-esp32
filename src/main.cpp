// HomeKit bridge for Mitsubishi mini-splits (CN105 via SwiCago HeatPump) on ESP32 + HomeSpan.
//
// HomeKit model (one accessory, services in this fixed order so HomeKit/HA ids stay stable):
//   Thermostat  target: Off / Heat / Cool / Auto           (+ setpoint, Auto thresholds)
//   Fan         Active + RotationSpeed 0..5                (0=QUIET 1=AUTO 2..5 = speed 1..4)
//   Slat        swing + tilt
//   Switch      "Dehumidify" (DRY mode)                    (optional, see DeviceConfig)
//
// How unit modes map to HomeKit (power ON unless stated):
//   HEAT / COOL / AUTO -> thermostat Heat / Cool / Auto, fan Active=1
//   FAN                -> thermostat Off, fan Active=1             (fan-only; used by the HA coil-dry automation)
//   DRY                -> thermostat Off, fan Active=0, Dehumidify=1
//   power OFF          -> thermostat Off, fan Active=0, Dehumidify=0
//
// Write rules (HomeKit -> unit):
//   thermostat Heat/Cool/Auto -> unit on in that mode
//   thermostat Off            -> unit off (cancels fan-only and dehumidify)
//   fan Active=1              -> if thermostat is Off: unit on in FAN mode; if heating/cooling: no mode change
//   fan Active=0              -> unit off
//   Dehumidify on / off       -> DRY mode / unit off (only if it was in DRY)
#include <Arduino.h>
#include <HomeSpan.h>
#include <HeatPump.h>
#include <math.h>
#include "config.h"
#include "DeviceConfig.h"
#include "HpSync.h"

#define FIRMWARE_VERSION "0.11"

HeatPump heatPump;
HpSync hpSync;

// Thermostat
SpanCharacteristic *temperatureDisplayUnits;
SpanCharacteristic *currentTemperature;
SpanCharacteristic *targetTemperature;
SpanCharacteristic *currentHeatingCoolingState;   // 0 off, 1 heat, 2 cool
SpanCharacteristic *targetHeatingCoolingState;    // 0 off, 1 heat, 2 cool, 3 auto
SpanCharacteristic *coolingThresholdTemperature;
SpanCharacteristic *heatingThresholdTemperature;

// Fan
SpanCharacteristic *fanActive;
SpanCharacteristic *fanRotationSpeed;

// Slat
SpanCharacteristic *currentSlatState;   // 0 fixed, 2 swinging
SpanCharacteristic *slatType;
SpanCharacteristic *swingMode;
SpanCharacteristic *currentTiltAngle;
SpanCharacteristic *targetTiltAngle;

// Dehumidify switch (null when disabled)
SpanCharacteristic *dehumidifyOn = nullptr;

// ---------------------------------------------------------------- helpers

template<class T>
static void setIfChanged(SpanCharacteristic *c, T v) {
    if (c && c->getVal<T>() != v) c->setVal(v);
}

static void setIfChangedF(SpanCharacteristic *c, float v) {
    if (c && fabsf(c->getVal<float>() - v) > 0.01f) c->setVal(v);
}

// Same, but never touches a characteristic that is part of the HomeKit write being processed.
static void setUnlessWritten(SpanCharacteristic *c, int v) {
    if (c && !c->updated()) setIfChanged<int>(c, v);
}

static float snapTemp(float t) {
    t = roundf(t * 2.0f) / 2.0f;
    return constrain(t, HP_MIN_TEMP_C, HP_MAX_TEMP_C);
}

// ---------------------------------------------------------------- unit <-> HomeKit mapping

struct HkView {
    int target = 0;     // TargetHeatingCoolingState
    int current = 0;    // CurrentHeatingCoolingState
    int fanActive = 0;
    int dehumidify = 0;
};

// One mapping, used both to publish what the unit reports and to predict state after a HomeKit write.
static HkView viewFor(const char *power, const char *mode, float setpoint) {
    HkView v;
    if (!power || strcmp(power, "ON") != 0 || !mode) return v;

    if (strcmp(mode, "HEAT") == 0) {
        v.target = 1; v.current = 1; v.fanActive = 1;
    } else if (strcmp(mode, "COOL") == 0) {
        v.target = 2; v.current = 2; v.fanActive = 1;
    } else if (strcmp(mode, "AUTO") == 0) {
        // The unit does not say whether it is heating or cooling in AUTO; infer from room vs setpoint.
        const float room = currentTemperature->getVal<float>();
        v.target = 3; v.current = (room < setpoint) ? 1 : 2; v.fanActive = 1;
    } else if (strcmp(mode, "FAN") == 0) {
        v.fanActive = 1;
    } else if (strcmp(mode, "DRY") == 0) {
        v.dehumidify = 1;
    }
    return v;
}

static const char *modeForTarget(int target) {
    switch (target) {
        case 1: return "HEAT";
        case 2: return "COOL";
        case 3: return "AUTO";
        default: return "FAN";   // not reached for target 0 in practice
    }
}

// HomeKit RotationSpeed 0..5 -> unit fan name
static const char *fanNameFor(int speed) {
    switch (speed) {
        case 0: return "QUIET";
        case 1: return "AUTO";
        case 2: return "1";
        case 3: return "2";
        case 4: return "3";
        case 5: return "4";
        default: return "AUTO";
    }
}

static int speedForFanName(const char *fan) {
    if (!fan) return 1;
    if (strcmp(fan, "QUIET") == 0) return 0;
    if (strcmp(fan, "AUTO") == 0) return 1;
    if (strcmp(fan, "1") == 0) return 2;
    if (strcmp(fan, "2") == 0) return 3;
    if (strcmp(fan, "3") == 0) return 4;
    if (strcmp(fan, "4") == 0) return 5;
    return 1;
}

static const char *vaneFromHomeKit() {
    if (swingMode->getNewVal() == 1) return "SWING";
    const int tilt = targetTiltAngle->getNewVal();
    if (tilt < 0) return "AUTO";
    if (tilt < 15) return "1";
    if (tilt < 30) return "2";
    if (tilt < 45) return "3";
    if (tilt < 60) return "4";
    return "5";
}

// ---------------------------------------------------------------- unit -> HomeKit

static void printHP(const heatpumpSettings &s) {
    LOG1("unit: power=%s mode=%s temp=%.1f fan=%s vane=%s\n", s.power, s.mode, s.temperature, s.fan, s.vane);
}

// Called by HpSync only when no HomeKit write is pending/unverified, so this cannot clobber a write.
static void publishSettings(const heatpumpSettings &s) {
    if (!s.power || !s.mode || !s.fan || !s.vane) return;   // incomplete packet
    printHP(s);

    const float setpoint = constrain(s.temperature, HP_MIN_TEMP_C, HP_MAX_TEMP_C);
    const HkView v = viewFor(s.power, s.mode, setpoint);

    setIfChangedF(targetTemperature, setpoint);
    setIfChangedF(heatingThresholdTemperature, constrain(setpoint - AUTO_THRESHOLD_BAND_C, HP_MIN_TEMP_C, HP_MAX_TEMP_C));
    setIfChangedF(coolingThresholdTemperature, constrain(setpoint + AUTO_THRESHOLD_BAND_C, HP_MIN_TEMP_C, HP_MAX_TEMP_C));

    setIfChanged<int>(targetHeatingCoolingState, v.target);
    setIfChanged<int>(currentHeatingCoolingState, v.current);
    setIfChanged<int>(fanActive, v.fanActive);
    setIfChanged<int>(dehumidifyOn, v.dehumidify);
    setIfChanged<int>(fanRotationSpeed, speedForFanName(s.fan));

    const bool swing = strcmp(s.vane, "SWING") == 0;
    setIfChanged<int>(currentSlatState, swing ? 2 : 0);
    setIfChanged<int>(swingMode, swing ? 1 : 0);
}

static void publishRoomTemp(float celsius) {
    LOG1("room temperature=%.1f\n", celsius);
    currentTemperature->setVal(celsius);
}

// ---------------------------------------------------------------- HomeKit -> unit

// Turns the characteristics written in the current HomeKit transaction into one partial change set for the
// unit. Safe to call from every service's update() in the same transaction: queueing is idempotent.
static void onHomeKitWrite() {
    HpWrite w;

    const int target = targetHeatingCoolingState->getNewVal();
    const int oldTarget = targetHeatingCoolingState->getVal();
    const bool targetWritten = targetHeatingCoolingState->updated();
    const bool activeWritten = fanActive->updated();
    const int active = fanActive->getNewVal();
    const bool dehumWritten = dehumidifyOn && dehumidifyOn->updated();

    // --- power / mode
    if (targetWritten) {
        if (target != 0) {
            w.power = "ON";
            w.mode = modeForTarget(target);
        } else if (activeWritten && active == 1) {
            w.power = "ON";          // "Off" and "fan on" in one write = fan-only
            w.mode = "FAN";
        } else {
            w.power = "OFF";         // thermostat Off = unit fully off, cancels fan-only/dry
        }
    } else if (dehumWritten) {
        if (dehumidifyOn->getNewVal() == 1) {
            w.power = "ON";
            w.mode = "DRY";
        } else if (dehumidifyOn->getVal() == 1) {
            w.power = "OFF";         // switching dehumidify off ends DRY
        }
    } else if (activeWritten) {
        if (active == 0) {
            w.power = "OFF";         // fan off = unit off
        } else if (oldTarget == 0 && fanActive->getVal() == 0) {
            w.power = "ON";          // was off or drying; heating/cooling/fan-only are left alone
            w.mode = "FAN";
        }
    }

    // --- setpoint. In Auto the HomeKit range is mapped to the unit's single setpoint (midpoint).
    const int effectiveTarget = targetWritten ? target : oldTarget;
    if (targetTemperature->updated()) {
        w.hasTemp = true;
        w.temperature = snapTemp(targetTemperature->getNewVal<float>());
    }
    if ((heatingThresholdTemperature->updated() || coolingThresholdTemperature->updated()) && effectiveTarget == 3) {
        w.hasTemp = true;
        w.temperature = snapTemp((heatingThresholdTemperature->getNewVal<float>() +
                                  coolingThresholdTemperature->getNewVal<float>()) / 2.0f);
    }

    // --- fan speed. A speed of 0 means QUIET, but Apple Home also sends a lone 0 when you tap or drag the slider
    // to the bottom. Only honour 0 as QUIET while the fan is (or is being turned) on.
    if (fanRotationSpeed->updated()) {
        const int speed = fanRotationSpeed->getNewVal();
        if (!(speed == 0 && active == 0)) w.fan = fanNameFor(speed);
    }

    // --- vane
    if (swingMode->updated() || targetTiltAngle->updated()) w.vane = vaneFromHomeKit();

    if (w.empty()) return;

    // Show the predicted result right away (only on characteristics this write didn't set itself).
    if (w.power) {
        const char *mode = w.mode ? w.mode : "";
        const HkView v = viewFor(w.power, mode, w.hasTemp ? w.temperature : targetTemperature->getVal<float>());
        setUnlessWritten(targetHeatingCoolingState, v.target);
        setUnlessWritten(currentHeatingCoolingState, v.current);
        setUnlessWritten(fanActive, v.fanActive);
        setUnlessWritten(dehumidifyOn, v.dehumidify);
    }
    hpSync.queue(w);
}

// ---------------------------------------------------------------- HomeKit services

struct ThermostatController final : Service::Thermostat {
    ThermostatController() {
        temperatureDisplayUnits = new Characteristic::TemperatureDisplayUnits(1); // 1 = Fahrenheit
        currentTemperature = new Characteristic::CurrentTemperature(21);
        targetTemperature = new Characteristic::TargetTemperature(21);
        targetTemperature->setRange(HP_MIN_TEMP_C, HP_MAX_TEMP_C, 0.5);
        currentHeatingCoolingState = new Characteristic::CurrentHeatingCoolingState();
        targetHeatingCoolingState = new Characteristic::TargetHeatingCoolingState();
        // range is the HAP default 0..3 (off/heat/cool/auto)
        coolingThresholdTemperature = new Characteristic::CoolingThresholdTemperature(22);
        coolingThresholdTemperature->setRange(HP_MIN_TEMP_C, HP_MAX_TEMP_C, 0.5);
        heatingThresholdTemperature = new Characteristic::HeatingThresholdTemperature(20);
        heatingThresholdTemperature->setRange(HP_MIN_TEMP_C, HP_MAX_TEMP_C, 0.5);
    }

    boolean update() override {
        onHomeKitWrite();
        return true;
    }

    // HomeSpan calls this every poll cycle. It drives the whole unit link (see HpSync.h).
    void loop() override {
        hpSync.loop();
    }
};

struct FanController final : Service::Fan {
    FanController() {
        fanActive = new Characteristic::Active();
        fanRotationSpeed = new Characteristic::RotationSpeed();
        fanRotationSpeed->setRange(0, 5, 1);
    }

    boolean update() override {
        onHomeKitWrite();
        return true;
    }
};

struct SlatController final : Service::Slat {
    SlatController() {
        currentSlatState = new Characteristic::CurrentSlatState();
        slatType = new Characteristic::SlatType(1);
        swingMode = new Characteristic::SwingMode();
        currentTiltAngle = new Characteristic::CurrentTiltAngle();
        targetTiltAngle = new Characteristic::TargetTiltAngle();
    }

    boolean update() override {
        onHomeKitWrite();
        return true;
    }
};

struct DehumidifySwitch final : Service::Switch {
    DehumidifySwitch() {
        dehumidifyOn = new Characteristic::On();
        new Characteristic::ConfiguredName("Dehumidify");
    }

    boolean update() override {
        onHomeKitWrite();
        return true;
    }
};

// ---------------------------------------------------------------- setup

TaskHandle_t h_HK_poll;

[[noreturn]] void HK_poll(void *) {
    for (;;) {
        homeSpan.poll();
    }
}

void setup() {
    Serial.begin(115200);
    deviceConfig.load();

    homeSpan.setLogLevel(1);
    if (STATUS_PIN > 0) homeSpan.setStatusPin(STATUS_PIN);
    if (CONTROL_PIN > 0) homeSpan.setControlPin(CONTROL_PIN);
    homeSpan.setSketchVersion(FIRMWARE_VERSION);
    // OTA: password-protected (set it once with the "O" serial command); safe-load rolls
    // back to the previous firmware if the new one fails to boot and reconnect.
    homeSpan.enableOTA(true, true);
    homeSpan.begin(Category::Thermostats, deviceConfig.name.c_str());
    registerDeviceCommands();

    new SpanAccessory();

    new Service::AccessoryInformation();
    new Characteristic::Name(deviceConfig.name.c_str());
    new Characteristic::Manufacturer("HomeSpan");
    new Characteristic::SerialNumber(deviceConfig.serial.c_str());
    new Characteristic::Model("Thermostat");
    new Characteristic::FirmwareRevision(FIRMWARE_VERSION);
    new Characteristic::Identify();

    new Service::HAPProtocolInformation();
    new Characteristic::Version("1.1.0");

    if (!heatPump.connect(&Serial2)) {
        LOG0("failed to connect to the heat pump\n");
    }
    // Deliberately NOT enableAutoUpdate()/enableExternalUpdate(): HpSync does all writing and verifying.

    // Service order is part of the HomeKit/HA identity of each entity: do not reorder, only append.
    new ThermostatController();
    new FanController();
    new SlatController();
    if (deviceConfig.dehumidify) new DehumidifySwitch();

    hpSync.begin(&heatPump, publishSettings, publishRoomTemp);

    xTaskCreatePinnedToCore(HK_poll, "HK_poll", 16384, nullptr, 1, &h_HK_poll, 0);
    delay(1000);
}

void loop() {
}
