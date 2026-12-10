/*
 * Copyright (C) 2026 LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 */

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <unistd.h>

#include <android-base/logging.h>
#include <android/binder_interface_utils.h>
#include <charger/healthd_mode_charger.h>
#include <health-impl/ChargerUtils.h>
#include <health-impl/HalHealthLoop.h>
#include <health-impl/Health.h>
#include <health/utils.h>

using aidl::android::hardware::health::HalHealthLoop;
using aidl::android::hardware::health::HalHealthLoopCallback;
using aidl::android::hardware::health::Health;
using aidl::android::hardware::health::HealthInfo;
using aidl::android::hardware::health::charger::ChargerCallback;

static constexpr const char* gInstanceName = "default";
static constexpr std::string_view gChargerArg{"--charger"};

static void init_healthd_config(healthd_config* config) {
    config->batteryChargeCounterPath =
            android::String8("/sys/class/power_supply/bms/charge_now");
    config->batteryFullChargeDesignCapacityUahPath =
            android::String8("/sys/class/power_supply/bms/charge_full_design");
}

namespace {

constexpr int kLedRed = 1 << 0;
constexpr int kLedGreen = 1 << 1;

void set_led(const char* path, bool on) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return;
    }
    const char* value = on ? "255" : "0";
    (void)write(fd, value, strlen(value));
    close(fd);
}

// Match the SOC -> LED mapping that libhealthd.msm used to apply in charger
// mode: red below 15%, amber (red + green) below 90%, green otherwise.
void update_charger_led(int32_t battery_level) {
    static int last_color = -1;
    int color;
    if (battery_level < 15) {
        color = kLedRed;
    } else if (battery_level < 90) {
        color = kLedRed | kLedGreen;
    } else {
        color = kLedGreen;
    }
    if (color == last_color) {
        return;
    }
    set_led("/sys/class/leds/red/brightness", color & kLedRed);
    set_led("/sys/class/leds/green/brightness", color & kLedGreen);
    last_color = color;
}

class SonyChargerLoopCallback : public HalHealthLoopCallback {
  public:
    SonyChargerLoopCallback(const std::shared_ptr<Health>& service,
                            ChargerCallback* charger_callback)
        : service_(service),
          charger_(std::make_unique<::android::Charger>(charger_callback)) {}

    void OnHeartbeat() override {
        service_->OnHeartbeat();
        charger_->OnHeartbeat();
    }

    int OnPrepareToWait() override {
        int timeout1 = service_->OnPrepareToWait();
        int timeout2 = charger_->OnPrepareToWait();
        if (timeout1 < 0) return timeout2;
        if (timeout2 < 0) return timeout1;
        return std::min(timeout1, timeout2);
    }

    void OnInit(HalHealthLoop*, struct healthd_config* config) override {
        charger_->OnInit(config);
    }

    void OnHealthInfoChanged(const HealthInfo& health_info) override {
        update_charger_led(health_info.batteryLevel);
        charger_->OnHealthInfoChanged(::android::ChargerHealthInfo{
                .battery_level = health_info.batteryLevel,
                .battery_status = health_info.batteryStatus,
        });
        service_->OnHealthInfoChanged(health_info);
    }

  private:
    std::shared_ptr<Health> service_;
    std::unique_ptr<::android::Charger> charger_;
};

int SonyChargerModeMain(const std::shared_ptr<Health>& binder,
                        const std::shared_ptr<ChargerCallback>& charger_callback) {
    auto loop_callback =
            std::make_shared<SonyChargerLoopCallback>(binder, charger_callback.get());
    auto hal_health_loop =
            std::make_shared<HalHealthLoop>(binder, std::move(loop_callback));
    charger_callback->set_hal_health_loop(hal_health_loop);
    return hal_health_loop->StartLoop();
}

}  // namespace

int main(int argc, char** argv) {
#ifdef __ANDROID_RECOVERY__
    android::base::InitLogging(argv, android::base::KernelLogger);
#endif

    auto config = std::make_unique<healthd_config>();
    ::android::hardware::health::InitHealthdConfig(config.get());
    init_healthd_config(config.get());

    auto binder = ndk::SharedRefBase::make<Health>(gInstanceName, std::move(config));

    if (argc >= 2 && argv[1] == gChargerArg) {
        return SonyChargerModeMain(binder, std::make_shared<ChargerCallback>(binder));
    }

    LOG(INFO) << "Starting health HAL.";
    auto hal_health_loop = std::make_shared<HalHealthLoop>(binder, binder);
    return hal_health_loop->StartLoop();
}
