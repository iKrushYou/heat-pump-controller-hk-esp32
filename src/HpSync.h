#pragma once
// HpSync: owns all traffic to the heat pump over CN105 and decides when HomeKit may be updated from it.
//
// Rules that make HomeKit writes stick:
//  * Writes are queued as a *partial* change set (only the fields HomeKit actually changed). When sent, the
//    change set is laid over the unit's latest settings, so changes made on the IR remote in the meantime
//    are preserved instead of being overwritten with stale HomeKit values.
//  * Nothing polled from the unit is published to HomeKit while a write is queued, in flight or unverified.
//  * A write is verified against a settings packet received after it was sent; mismatches are retried up to
//    HP_WRITE_MAX_ATTEMPTS, after which the unit's real state is published (HomeKit reverts honestly).
//  * The library's autoUpdate/externalUpdate is NOT used; it silently re-synced wantedSettings from every
//    received packet and raced with this logic.
#include <Arduino.h>
#include <HeatPump.h>
#include <math.h>
#include "config.h"

// Fields of a pending write; null / false = leave unchanged. Strings are HeatPump library names
// ("ON", "COOL", "AUTO", "QUIET", "3", ...).
struct HpWrite {
    const char *power = nullptr;
    const char *mode = nullptr;
    bool hasTemp = false;
    float temperature = 0;
    const char *fan = nullptr;
    const char *vane = nullptr;

    bool empty() const { return !power && !mode && !hasTemp && !fan && !vane; }

    // later values win
    void merge(const HpWrite &o) {
        if (o.power) power = o.power;
        if (o.mode) mode = o.mode;
        if (o.hasTemp) {
            hasTemp = true;
            temperature = o.temperature;
        }
        if (o.fan) fan = o.fan;
        if (o.vane) vane = o.vane;
    }
};

class HpSync {
public:
    // settings = last settings packet from the unit; called only when no write is outstanding.
    using SettingsFn = void (*)(const heatpumpSettings &settings);
    using RoomTempFn = void (*)(float celsius);

    void begin(HeatPump *hp, SettingsFn onSettings, RoomTempFn onRoomTemp) {
        hp_ = hp;
        onSettings_ = onSettings;
        onRoomTemp_ = onRoomTemp;
        nextReconnect_ = millis() + HP_RECONNECT_INTERVAL_MS;   // setup() already tried once
        // Timestamp every settings packet so we know when state is fresh.
        // packet layout (library): [1]=0x62 reply, [5]=0x02 settings
        hp_->setPacketCallback([this](byte *packet, unsigned int, char *dir) {
            if (strcmp(dir, "packetRecv") == 0 && packet[1] == 0x62 && packet[5] == 0x02) {
                lastSettingsRx_ = millis();
                haveSettings_ = true;
                settingsSeq_++;
            }
        });
    }

    bool haveSettings() const { return haveSettings_; }
    bool busy() const { return phase_ != IDLE; }

    // Queue a change; restarts the debounce and the attempt counter.
    void queue(const HpWrite &w) {
        if (w.empty()) return;
        want_.merge(w);
        attempts_ = 0;
        phase_ = DEBOUNCE;
        dueAt_ = millis() + HK_WRITE_DEBOUNCE_MS;
        LOG1("HpSync: queued write (power=%s mode=%s temp=%s%.1f fan=%s vane=%s)\n", s(want_.power), s(want_.mode),
             want_.hasTemp ? "" : "-", want_.temperature, s(want_.fan), s(want_.vane));
    }

    void loop() {
        const unsigned long now = millis();

        if (reached(nextPump_, now)) {
            nextPump_ = now + HP_PUMP_INTERVAL_MS;
            // HeatPump::sync() does a blocking (~6 s) connect() whenever the link is down, and we run on
            // HomeSpan's task, so back off hard while disconnected or HomeKit handshakes time out.
            if (hp_->isConnected() || reached(nextReconnect_, now)) {
                if (!hp_->isConnected()) {
                    nextReconnect_ = now + HP_RECONNECT_INTERVAL_MS;
                    LOG0("HpSync: unit link down, reconnecting (blocks ~6 s)\n");
                }
                hp_->sync();
                pollRoomTemp();
            }
        }

        switch (phase_) {
            case DEBOUNCE:
                if (reached(dueAt_, now)) sendWrite(now);
                break;
            case VERIFY:
                verify(now);
                break;
            case IDLE:
                if (settingsSeq_ != publishedSeq_ && reached(quietUntil_, now)) {
                    publishedSeq_ = settingsSeq_;
                    onSettings_(hp_->getSettings());
                }
                break;
        }
    }

private:
    enum Phase { IDLE, DEBOUNCE, VERIFY };

    HeatPump *hp_ = nullptr;
    SettingsFn onSettings_ = nullptr;
    RoomTempFn onRoomTemp_ = nullptr;

    Phase phase_ = IDLE;
    HpWrite want_;               // accumulated change set not yet verified
    int attempts_ = 0;
    unsigned long dueAt_ = 0;    // DEBOUNCE: when to send
    unsigned long sentAt_ = 0;   // VERIFY: when the write went out
    unsigned long nextPump_ = 0;
    unsigned long nextReconnect_ = 0;
    unsigned long quietUntil_ = 0;
    unsigned long lastSettingsRx_ = 0;
    bool haveSettings_ = false;
    uint32_t settingsSeq_ = 0, publishedSeq_ = 0;
    float lastRoomTemp_ = 0;

    // wrap-safe "now >= t"
    static bool reached(unsigned long t, unsigned long now) { return (long) (now - t) >= 0; }
    static const char *s(const char *p) { return p ? p : "-"; }

    void pollRoomTemp() {
        const float t = hp_->getRoomTemperature();
        if (t > 0.0f && fabsf(t - lastRoomTemp_) > 0.01f) {
            lastRoomTemp_ = t;
            onRoomTemp_(t);
        }
    }

    void sendWrite(unsigned long now) {
        if (!haveSettings_) {
            // never write over settings we have not read yet
            dueAt_ = now + 1000;
            return;
        }
        heatpumpSettings st = hp_->getSettings();
        if (want_.power) st.power = want_.power;
        if (want_.mode) st.mode = want_.mode;
        if (want_.hasTemp) st.temperature = want_.temperature;
        if (want_.fan) st.fan = want_.fan;
        if (want_.vane) st.vane = want_.vane;

        attempts_++;
        LOG1("HpSync: sending write, attempt %d: power=%s mode=%s temp=%.1f fan=%s vane=%s\n", attempts_, st.power,
             st.mode, st.temperature, st.fan, st.vane);
        hp_->setSettings(st);
        const bool ok = hp_->update();   // blocks up to ~2 s; also makes the next sync() request settings
        if (!ok) LOG0("HpSync: unit did not acknowledge write\n");
        sentAt_ = millis();
        phase_ = VERIFY;
    }

    void verify(unsigned long now) {
        const bool fresh = haveSettings_ && (long) (lastSettingsRx_ - (sentAt_ + HP_VERIFY_SETTLE_MS)) >= 0;
        if (!fresh) {
            if ((long) (now - (sentAt_ + HP_VERIFY_TIMEOUT_MS)) >= 0) retryOrGiveUp(now, "no settings reply");
            return;
        }
        if (matches(hp_->getSettings())) {
            LOG1("HpSync: write verified\n");
            finish(now);
        } else {
            retryOrGiveUp(now, "mismatch");
        }
    }

    void retryOrGiveUp(unsigned long now, const char *why) {
        if (attempts_ < HP_WRITE_MAX_ATTEMPTS) {
            LOG0("HpSync: write not applied (%s), retrying\n", why);
            phase_ = DEBOUNCE;
            dueAt_ = now + 500;
        } else {
            LOG0("HpSync: write not applied (%s), giving up; HomeKit will follow the unit\n", why);
            finish(now);
        }
    }

    // Done (verified or abandoned): drop the change set and publish the unit's real state immediately.
    void finish(unsigned long now) {
        want_ = HpWrite();
        phase_ = IDLE;
        quietUntil_ = now + HP_QUIET_AFTER_WRITE_MS;
        publishedSeq_ = settingsSeq_;
        onSettings_(hp_->getSettings());
    }

    bool matches(const heatpumpSettings &c) const {
        if (want_.power && strcmp(c.power, want_.power) != 0) return false;
        // mode is irrelevant to the unit while off
        if (want_.mode && strcmp(c.power, "ON") == 0 && strcmp(c.mode, want_.mode) != 0) return false;
        // unit may round to whole degrees
        if (want_.hasTemp && fabsf(c.temperature - want_.temperature) >= 1.0f) return false;
        if (want_.fan && strcmp(c.fan, want_.fan) != 0) return false;
        if (want_.vane && strcmp(c.vane, want_.vane) != 0) return false;
        return true;
    }
};
