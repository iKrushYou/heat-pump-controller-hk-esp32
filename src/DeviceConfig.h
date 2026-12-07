#pragma once
// Per-device identity, stored in NVS so every unit can run the same firmware image.
// Configure over the serial monitor (115200) with the commands registered in registerDeviceCommands().
#include <Arduino.h>
#include <Preferences.h>
#include <HomeSpan.h>

struct DeviceConfig {
    String name = "Thermostat";   // HomeKit accessory name + Bonjour display name
    String serial;                // AccessoryInformation serial number (defaults to chip MAC)
    bool dehumidify = true;       // expose the "Dehumidify" switch (DRY mode)

    static const char *ns() { return "hpcfg"; }

    static String macSerial() {
        char buf[20];
        snprintf(buf, sizeof(buf), "HP-%012llX", ESP.getEfuseMac());
        return String(buf);
    }

    void load() {
        Preferences p;
        p.begin(ns(), true);
        name = p.getString("name", name);
        serial = p.getString("serial", macSerial());
        dehumidify = p.getBool("dehum", dehumidify);
        p.end();
    }

    static void save(const char *key, const String &value) {
        Preferences p;
        p.begin(ns(), false);
        p.putString(key, value);
        p.end();
    }

    static void saveBool(const char *key, bool value) {
        Preferences p;
        p.begin(ns(), false);
        p.putBool(key, value);
        p.end();
    }
};

static DeviceConfig deviceConfig;  // single translation unit (main.cpp) includes this header

namespace {
    String argOf(const char *buf) {
        String s(buf);
        s.trim();
        return s;
    }

    void cmdName(const char *buf) {
        const String v = argOf(buf);
        if (v.length() == 0 || v.length() > 40) {
            Serial.println("usage: N <name>   (1-40 chars, e.g. 'N Bedroom Heat Pump')");
            return;
        }
        DeviceConfig::save("name", v);
        Serial.printf("name set to '%s' - restarting\n", v.c_str());
        delay(200);
        ESP.restart();
    }

    void cmdSerial(const char *buf) {
        const String v = argOf(buf);
        if (v.length() == 0 || v.length() > 40) {
            Serial.println("usage: n <serial>   (1-40 chars, e.g. 'n AK-0001')");
            return;
        }
        DeviceConfig::save("serial", v);
        Serial.printf("serial set to '%s' - restarting\n", v.c_str());
        delay(200);
        ESP.restart();
    }

    void cmdDehumidify(const char *buf) {
        const String v = argOf(buf);
        if (v != "0" && v != "1") {
            Serial.println("usage: D <0|1>   (1 = expose the Dehumidify switch)");
            return;
        }
        DeviceConfig::saveBool("dehum", v == "1");
        Serial.printf("dehumidify switch %s - restarting\n", v == "1" ? "enabled" : "disabled");
        delay(200);
        ESP.restart();
    }

    void cmdShowConfig(const char *) {
        Serial.printf("name=%s serial=%s dehumidify=%d\n", deviceConfig.name.c_str(), deviceConfig.serial.c_str(),
                      deviceConfig.dehumidify);
    }
}

// Pairing code is NOT handled here: use HomeSpan's built-in 'S <8 digits>' command (also stored in NVS).
inline void registerDeviceCommands() {
    new SpanUserCommand('N', "<name> - set HomeKit accessory name and restart", cmdName);
    new SpanUserCommand('n', "<serial> - set accessory serial number and restart", cmdSerial);
    new SpanUserCommand('D', "<0|1> - hide/show the Dehumidify (DRY) switch and restart", cmdDehumidify);
    new SpanUserCommand('c', "- show this device's name/serial/dehumidify config", cmdShowConfig);
}
