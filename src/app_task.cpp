/*
 * Copyright (c) 2025 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

#include "app_task.h"

#include "app/matter_init.h"
#include "app/task_executor.h"
#include "board/board.h"
#include "clusters/identify.h"
#include "lib/core/CHIPError.h"
#include "tinyenv_device_identity.h"
#include "temperature_sharing.h"

#include <app/server/Server.h>
#include <app-common/zap-generated/attributes/Accessors.h>
#include <lib/support/Span.h>
#include <openthread.h>
#include <openthread/thread.h>
#include <openthread/platform/radio.h>
#include <platform/ThreadStackManager.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/reboot.h>
#include <hal/nrf_saadc.h>
#include <hal/nrf_power.h>
#include <zephyr/dt-bindings/adc/nrf-saadc.h>
#include <zephyr/devicetree.h>

#include <atomic>
#include <cmath>
#include <cstring>

#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(app, CONFIG_CHIP_APP_LOG_LEVEL);

#if defined(CONFIG_TINYENV_VERBOSE_LOGS)
#define VLOG_DBG(...) LOG_DBG(__VA_ARGS__)
#else
#define VLOG_DBG(...)                                                                         \
	do {                                                                                   \
	} while (0)
#endif

#ifndef CONFIG_TINYENV_DIAG_SNAPSHOT_INTERVAL_SEC
#define CONFIG_TINYENV_DIAG_SNAPSHOT_INTERVAL_SEC 600
#endif

#ifndef CONFIG_TINYENV_DIAG_DETACHED_REBOOT_SEC
#define CONFIG_TINYENV_DIAG_DETACHED_REBOOT_SEC 300
#endif

#ifndef CONFIG_TINYENV_DIAG_WATCHDOG_TIMEOUT_SEC
#define CONFIG_TINYENV_DIAG_WATCHDOG_TIMEOUT_SEC 180
#endif

using namespace ::chip;
using namespace ::chip::app;
using namespace ::chip::DeviceLayer;

namespace
{
#ifndef TINYENV_STATUS_LED_ENABLED
#define TINYENV_STATUS_LED_ENABLED 1
#endif

constexpr uint32_t kLedHeartbeatIntervalMs = 5000;
constexpr uint32_t kLedHeartbeatOnMs = 200;
constexpr bool kEnableHeartbeat = false;
constexpr bool kEnableSleepLogs = false;
constexpr bool kEnableSensorLogs = false;
constexpr bool kEnableDiagnosticMode = IS_ENABLED(CONFIG_TINYENV_DIAGNOSTIC_MODE);
constexpr int64_t kDiagSnapshotIntervalMs =
	static_cast<int64_t>(CONFIG_TINYENV_DIAG_SNAPSHOT_INTERVAL_SEC) * 1000;
constexpr int64_t kDetachedRebootThresholdMs =
	static_cast<int64_t>(CONFIG_TINYENV_DIAG_DETACHED_REBOOT_SEC) * 1000;

constexpr float kPlaceholderBatteryVolts = 3.69f;
constexpr float kBatteryGain = 1.0f; /* calibration placeholder */
constexpr float kVbatDividerRatio = (1000000.0f + 510000.0f) / 510000.0f; /* 1M/510k */
constexpr float kAdcRefVolts = 0.6f;
constexpr float kAdcGainVal = 1.0f / 6.0f;
constexpr uint8_t kAdcResolution = 12;
constexpr uint8_t kBatterySampleCount = 4;
constexpr uint8_t kBatterySampleDelayMs = 1;
constexpr uint8_t kVbatEnablePin = 14; /* P0.14 */
constexpr uint8_t kVbatAdcChannelId = 0;
constexpr uint8_t kVbatAdcInput = NRF_SAADC_AIN7; /* P0.31 / AIN7 */

Nrf::Matter::IdentifyCluster sIdentifyCluster(AppTask::kTemperatureSensorEndpointId);

#ifdef CONFIG_CHIP_ICD_UAT_SUPPORT
#define UAT_BUTTON_MASK DK_BTN3_MSK
#endif

const struct device *sAdcDev = DEVICE_DT_GET(DT_NODELABEL(adc));
const struct device *sGpioDev = DEVICE_DT_GET(DT_NODELABEL(gpio0));
const struct device *sI2c0Dev = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(i2c0));
const struct device *sWdtDev = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(wdt0));

constexpr const char *kDiagKeyBootCount = "tinyenv/diag/boot_count";
constexpr const char *kDiagKeyWdtResetCount = "tinyenv/diag/wdt_reset_count";
constexpr const char *kDiagKeyThreadDetachCount = "tinyenv/diag/thread_detach_count";
constexpr const char *kDiagKeyThreadReattachCount = "tinyenv/diag/thread_reattach_count";
constexpr const char *kDiagKeySensorFailureCount = "tinyenv/diag/sensor_failure_count";
constexpr const char *kDiagKeyAdcFailureCount = "tinyenv/diag/adc_failure_count";
constexpr const char *kDiagKeyLastResetReas = "tinyenv/diag/last_reset_reas";
constexpr const char *kDiagKeyLastUptimeSec = "tinyenv/diag/last_uptime_sec";
constexpr const char *kDiagKeyLastThreadRole = "tinyenv/diag/last_thread_role";

static bool SaveDiagValue(const char *key, uint32_t value)
{
	return settings_save_one(key, &value, sizeof(value)) == 0;
}

struct DiagLoadContext {
	uint32_t bootCount = 0;
	uint32_t wdtResetCount = 0;
	uint32_t threadDetachCount = 0;
	uint32_t threadReattachCount = 0;
	uint32_t sensorFailureCount = 0;
	uint32_t adcFailureCount = 0;
	uint32_t lastResetReas = 0;
};

static int DiagLoadCb(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg, void *param)
{
	auto *ctx = static_cast<DiagLoadContext *>(param);
	uint32_t value = 0;
	if (len != sizeof(value) || read_cb(cb_arg, &value, sizeof(value)) != static_cast<ssize_t>(sizeof(value))) {
		return 0;
	}

	if (strcmp(key, "boot_count") == 0) {
		ctx->bootCount = value;
	} else if (strcmp(key, "wdt_reset_count") == 0) {
		ctx->wdtResetCount = value;
	} else if (strcmp(key, "thread_detach_count") == 0) {
		ctx->threadDetachCount = value;
	} else if (strcmp(key, "thread_reattach_count") == 0) {
		ctx->threadReattachCount = value;
	} else if (strcmp(key, "sensor_failure_count") == 0) {
		ctx->sensorFailureCount = value;
	} else if (strcmp(key, "adc_failure_count") == 0) {
		ctx->adcFailureCount = value;
	} else if (strcmp(key, "last_reset_reas") == 0) {
		ctx->lastResetReas = value;
	}
	return 0;
}

#define LED0_NODE DT_ALIAS(led0)
#define LED1_NODE DT_ALIAS(led1)
#define LED2_NODE DT_ALIAS(led2)

#if DT_NODE_HAS_STATUS(LED0_NODE, okay)
static const struct gpio_dt_spec sLedRed = GPIO_DT_SPEC_GET(LED0_NODE, gpios);
#endif
#if DT_NODE_HAS_STATUS(LED1_NODE, okay)
static const struct gpio_dt_spec sLedGreen = GPIO_DT_SPEC_GET(LED1_NODE, gpios);
#endif
#if DT_NODE_HAS_STATUS(LED2_NODE, okay)
static const struct gpio_dt_spec sLedBlue = GPIO_DT_SPEC_GET(LED2_NODE, gpios);
#endif

#if DT_NODE_HAS_STATUS(LED0_NODE, okay) || DT_NODE_HAS_STATUS(LED1_NODE, okay) || \
	DT_NODE_HAS_STATUS(LED2_NODE, okay)
static constexpr bool kStatusLedEnabled =
	(TINYENV_STATUS_LED_ENABLED != 0) && IS_ENABLED(CONFIG_TINYENV_ENABLE_STATUS_LED_ACTIVITY);
K_THREAD_STACK_DEFINE(sLedStack, 512);
static struct k_thread sLedThread;
static std::atomic<bool> sPulseActive{false};

#if DT_HAS_ALIAS(wake_btn)
static const struct gpio_dt_spec sWakeBtn = GPIO_DT_SPEC_GET(DT_ALIAS(wake_btn), gpios);
static struct gpio_callback sWakeBtnCb;
#endif

// XIAO nRF52840 RGB LED is active-high (1 = on, 0 = off).
static inline void SetLedState(const struct gpio_dt_spec & led, bool on)
{
	if (!device_is_ready(led.port)) {
		return;
	}
	gpio_pin_set_dt(&led, on ? 1 : 0);
}

static void SetLeds(bool redOn, bool greenOn, bool blueOn)
{
#if DT_NODE_HAS_STATUS(LED0_NODE, okay)
	SetLedState(sLedRed, redOn);
#endif
#if DT_NODE_HAS_STATUS(LED1_NODE, okay)
	SetLedState(sLedGreen, greenOn);
#endif
#if DT_NODE_HAS_STATUS(LED2_NODE, okay)
	SetLedState(sLedBlue, blueOn);
#endif
}

static void LedStatusThread(void *, void *, void *)
{
	uint32_t elapsed = 0;

	while (true) {
		if (!kStatusLedEnabled) {
			SetLeds(false, false, false);
			k_sleep(K_MSEC(500));
			continue;
		}

		if (sPulseActive.load()) {
			k_sleep(K_MSEC(50));
			continue;
		}

		const bool commissioned = chip::Server::GetInstance().GetFabricTable().FabricCount() > 0;
		const bool commissioning =
			chip::Server::GetInstance().GetCommissioningWindowManager().IsCommissioningWindowOpen();

		if (commissioning) {
			SetLeds(false, false, true);
		} else if (!commissioned) {
			SetLeds(true, false, false);
		} else {
			if (kEnableHeartbeat) {
				const bool heartbeatOn = elapsed < kLedHeartbeatOnMs;
				SetLeds(false, heartbeatOn, false);
				elapsed = (elapsed + 200) % kLedHeartbeatIntervalMs;
			} else {
				SetLeds(false, false, false);
			}
		}

		k_sleep(K_MSEC(200));
	}
}
#endif

static void LogI2CBusScan()
{
	static constexpr uint8_t kSht4xI2cAddress = 0x44;
	static constexpr uint8_t kSht4xSoftResetCommand = 0x94;

	if (!sI2c0Dev || !device_is_ready(sI2c0Dev)) {
		LOG_ERR("I2C0 not ready");
		return;
	}

	const int err = i2c_write(sI2c0Dev, &kSht4xSoftResetCommand, sizeof(kSht4xSoftResetCommand),
				  kSht4xI2cAddress);
	if (err == 0) {
		LOG_WRN("I2C0 SHT4x probe acknowledged at 0x%02X", kSht4xI2cAddress);
	} else {
		LOG_ERR("No SHT4x ACK on I2C0 address 0x%02X: %d", kSht4xI2cAddress, err);
	}
}

static void PulseGreenOnce()
{
	if (!IS_ENABLED(CONFIG_TINYENV_ENABLE_STATUS_LED_ACTIVITY)) {
		return;
	}

#if DT_NODE_HAS_STATUS(LED1_NODE, okay)
	sPulseActive.store(true);
	SetLedState(sLedGreen, true);
	k_sleep(K_MSEC(200));
	SetLedState(sLedGreen, false);
	sPulseActive.store(false);
#else
	k_sleep(K_MSEC(200));
#endif
}

static void InitWakeButton()
{
#if DT_HAS_ALIAS(wake_btn)
	auto wakeButtonHandler = [](const struct device *dev, struct gpio_callback *cb, uint32_t pins) {
		ARG_UNUSED(dev);
		ARG_UNUSED(cb);
		ARG_UNUSED(pins);

		if (kEnableSleepLogs) {
			LOG_WRN("Wake button pressed.");
		}
		Server::GetInstance().GetICDManager().OnNetworkActivity();
	};

	if (!device_is_ready(sWakeBtn.port)) {
		LOG_ERR("Wake button GPIO not ready");
		return;
	}

	int err = gpio_pin_configure_dt(&sWakeBtn, GPIO_INPUT);
	if (err) {
		LOG_ERR("Wake button config failed: %d", err);
		return;
	}

	err = gpio_pin_interrupt_configure_dt(&sWakeBtn, GPIO_INT_EDGE_TO_ACTIVE);
	if (err) {
		LOG_ERR("Wake button interrupt config failed: %d", err);
		return;
	}

	gpio_init_callback(&sWakeBtnCb, wakeButtonHandler, BIT(sWakeBtn.pin));
	gpio_add_callback(sWakeBtn.port, &sWakeBtnCb);
#endif
}

const char *ThreadRoleToString(otDeviceRole role)
{
	switch (role) {
	case OT_DEVICE_ROLE_DISABLED:
		return "disabled";
	case OT_DEVICE_ROLE_DETACHED:
		return "detached";
	case OT_DEVICE_ROLE_CHILD:
		return "child";
	case OT_DEVICE_ROLE_ROUTER:
		return "router";
	case OT_DEVICE_ROLE_LEADER:
		return "leader";
	default:
		return "unknown";
	}
}

TemperatureSharing::Profile sTemperatureProfile;

} /* namespace */

void AppTask::ButtonEventHandler(Nrf::ButtonState state, Nrf::ButtonMask hasChanged)
{
#ifdef CONFIG_CHIP_ICD_UAT_SUPPORT
	if ((UAT_BUTTON_MASK & state & hasChanged)) {
		LOG_INF("ICD UserActiveMode has been triggered.");
		Server::GetInstance().GetICDManager().OnNetworkActivity();
	}
#endif
}

void AppTask::UpdateTemperatureTimeoutCallback(k_timer *timer)
{
	if (!timer || !timer->user_data) {
		return;
	}

	DeviceLayer::PlatformMgr().ScheduleWork(
		[](intptr_t p) {
			if (kEnableSleepLogs) {
				LOG_WRN("Waking from sleep. Updating sensors...");
			}
			if (!AppTask::Instance().UpdateSensorReadings(false)) {
				return;
			}

			AppTask::Instance().UpdateMatterAttributes();
			PulseGreenOnce();
			AppTask::Instance().MaybeLogAndPersistHealthSnapshot();
			AppTask::Instance().DiagFeedWatchdog();
			if (kEnableSleepLogs) {
				LOG_WRN("Entering sleep for %u seconds.", kSensorUpdateIntervalMs / 1000);
			}
		},
			reinterpret_cast<intptr_t>(timer->user_data));
}

void AppTask::CommissionPolicyTimeoutCallback(k_timer *timer)
{
	if (!timer || !timer->user_data) {
		return;
	}

	DeviceLayer::PlatformMgr().ScheduleWork(
		[](intptr_t p) { static_cast<AppTask *>(reinterpret_cast<void *>(p))->UpdateCommissioningAwakePolicy(); },
		reinterpret_cast<intptr_t>(timer->user_data));
}

CHIP_ERROR AppTask::Init()
{
	/* Initialize Matter stack */
	Nrf::Matter::InitData initData;
	initData.mPreServerInitClbk = TinyEnvConfigureRuntimeMatterIdentity;
	initData.mPostServerInitClbk = []() -> CHIP_ERROR {
#if !IS_ENABLED(CONFIG_CHIP_OTA_REQUESTOR)
		// UF2 builds keep the cluster for version reporting but have no OTA
		// requestor to transition UpdateState from Unknown to Idle.
		using namespace Clusters::OtaSoftwareUpdateRequestor;
		const auto progressStatus = Attributes::UpdateStateProgress::Set(chip::kRootEndpointId,
			app::DataModel::NullNullable);
		const auto stateStatus = Attributes::UpdateState::Set(chip::kRootEndpointId, OTAUpdateStateEnum::kIdle);
		if (progressStatus != Protocols::InteractionModel::Status::Success ||
		    stateStatus != Protocols::InteractionModel::Status::Success) {
			LOG_ERR("Could not initialize disabled OTA requestor attributes");
		}
#endif
		// Nordic's server setup installs its own provider after the pre-init hook.
		return TinyEnvInstallRuntimeDeviceInstanceInfoProvider();
	};
	ReturnErrorOnFailure(Nrf::Matter::PrepareServer(initData));
	DiagOnBoot();

#if DT_NODE_HAS_STATUS(LED0_NODE, okay) || DT_NODE_HAS_STATUS(LED1_NODE, okay) || \
	DT_NODE_HAS_STATUS(LED2_NODE, okay)
	if (kStatusLedEnabled) {
#if DT_NODE_HAS_STATUS(LED0_NODE, okay)
		if (device_is_ready(sLedRed.port)) {
			(void)gpio_pin_configure_dt(&sLedRed, GPIO_OUTPUT_INACTIVE);
		}
#endif
#if DT_NODE_HAS_STATUS(LED1_NODE, okay)
		if (device_is_ready(sLedGreen.port)) {
			(void)gpio_pin_configure_dt(&sLedGreen, GPIO_OUTPUT_INACTIVE);
		}
#endif
#if DT_NODE_HAS_STATUS(LED2_NODE, okay)
		if (device_is_ready(sLedBlue.port)) {
			(void)gpio_pin_configure_dt(&sLedBlue, GPIO_OUTPUT_INACTIVE);
		}
#endif
		k_thread_create(&sLedThread, sLedStack, K_THREAD_STACK_SIZEOF(sLedStack),
				LedStatusThread, NULL, NULL, NULL, 5, 0, K_NO_WAIT);
	}
#endif

	if (!IS_ENABLED(CONFIG_TINYENV_DISABLE_BOARD_UI)) {
		if (!Nrf::GetBoard().Init(ButtonEventHandler)) {
			LOG_ERR("User interface initialization failed.");
			return CHIP_ERROR_INCORRECT_STATE;
		}

		/* Register Matter event handler that controls the connectivity status LED based on the captured Matter
		 * network state. */
		ReturnErrorOnFailure(Nrf::Matter::RegisterEventHandler(Nrf::Board::DefaultMatterEventHandler, 0));
	}

	ReturnErrorOnFailure(sIdentifyCluster.Init());

	mSht4x = DEVICE_DT_GET_ANY(sensirion_sht4x);
	if (mSht4x && device_is_ready(mSht4x)) {
		mShtReady = true;
		LOG_WRN("SHT4x sensor ready: %s", mSht4x->name);
	} else {
		mShtReady = false;
		LOG_ERR("SHT4x sensor not ready");
	}
	if (IS_ENABLED(CONFIG_TINYENV_ENABLE_BOOT_I2C_SCAN)) {
		LogI2CBusScan();
	}
	InitWakeButton();
	DiagInitWatchdog();

#ifdef CONFIG_CHIP_ICD_UAT_SUPPORT
	{
		using IcdHint = Clusters::IcdManagement::UserActiveModeTriggerBitmap;
		chip::BitMask<IcdHint> hint;
		hint.Set(IcdHint::kPowerCycle);
		hint.Set(IcdHint::kCustomInstruction);
		Clusters::IcdManagement::Attributes::UserActiveModeTriggerHint::Set(chip::kRootEndpointId, hint);

		static constexpr char kUatInstruction[] = "Power cycle device to wake";
		Clusters::IcdManagement::Attributes::UserActiveModeTriggerInstruction::Set(
			chip::kRootEndpointId, CharSpan::fromCharString(kUatInstruction));
	}
#endif

	ReturnErrorOnFailure(Nrf::Matter::StartServer());
	return DeviceLayer::PlatformMgr().ScheduleWork([](intptr_t) {
		using TemperatureSharing::BootPolicy;
		constexpr auto policy = IS_ENABLED(CONFIG_TINYENV_MMWS_COMPATIBLE) ? BootPolicy::DefaultOn :
			(IS_ENABLED(CONFIG_TINYENV_DIAGNOSTIC_MODE) ? BootPolicy::Preserve : BootPolicy::DefaultOff);
		const auto error = sTemperatureProfile.Start(kTemperatureSensorEndpointId,
			policy, [](FabricIndex index, CHIP_ERROR result) {
				LOG_WRN("Temperature sharing profile, fabric %u: %s", unsigned(index), result.AsString());
			});
		if (error != CHIP_NO_ERROR) {
			LOG_ERR("Could not start temperature sharing profile: %s", error.AsString());
		}
	}, 0);
}

CHIP_ERROR AppTask::StartApp()
{
	ReturnErrorOnFailure(Init());

	DataModel::Nullable<int16_t> val;
	Protocols::InteractionModel::Status status =
		Clusters::TemperatureMeasurement::Attributes::MinMeasuredValue::Get(kTemperatureSensorEndpointId, val);

	if (status != Protocols::InteractionModel::Status::Success || val.IsNull()) {
		LOG_ERR("Failed to get temperature measurement min value %x", to_underlying(status));
		return CHIP_ERROR_INCORRECT_STATE;
	}

	static constexpr int16_t kSht4xMinCentiDegC = -4000;
	static constexpr int16_t kSht4xMaxCentiDegC = 12500;

	Clusters::TemperatureMeasurement::Attributes::MinMeasuredValue::Set(kTemperatureSensorEndpointId,
									   kSht4xMinCentiDegC);
	Clusters::TemperatureMeasurement::Attributes::MaxMeasuredValue::Set(kTemperatureSensorEndpointId,
									   kSht4xMaxCentiDegC);

	mTemperatureSensorMinValue = kSht4xMinCentiDegC;
	mTemperatureSensorMaxValue = kSht4xMaxCentiDegC;

	k_timer_init(&mTimer, AppTask::UpdateTemperatureTimeoutCallback, nullptr);
	k_timer_user_data_set(&mTimer, this);
	k_timer_start(&mTimer, K_MSEC(kSensorUpdateIntervalMs), K_MSEC(kSensorUpdateIntervalMs));
	k_timer_init(&mCommissionPolicyTimer, AppTask::CommissionPolicyTimeoutCallback, nullptr);
	k_timer_user_data_set(&mCommissionPolicyTimer, this);
	k_timer_start(&mCommissionPolicyTimer, K_MSEC(1000), K_MSEC(kCommissionAwakeKickPeriodMs));

	if (UpdateSensorReadings(true)) {
		UpdateMatterAttributes();
		PulseGreenOnce();
		MaybeLogAndPersistHealthSnapshot();
	}

	while (true) {
		DiagFeedWatchdog();
		Nrf::DispatchNextTask();
	}

	return CHIP_NO_ERROR;
}

bool AppTask::IsCommissioned() const
{
	return Server::GetInstance().GetFabricTable().FabricCount() > 0;
}

void AppTask::UpdateCommissioningAwakePolicy()
{
	const int64_t nowMs = k_uptime_get();
	HandleThreadStateChange(OT_CHANGED_THREAD_ROLE | OT_CHANGED_THREAD_RLOC_ADDED |
				OT_CHANGED_THREAD_RLOC_REMOVED | OT_CHANGED_THREAD_PARTITION_ID);
	const bool windowOpen = Server::GetInstance().GetCommissioningWindowManager().IsCommissioningWindowOpen();

	if (windowOpen != mCommissioningWindowOpen) {
		mCommissioningWindowOpen = windowOpen;
		if (windowOpen) {
			mStayAwakeUntilMs = 0;
			if (kEnableSleepLogs) {
				LOG_WRN("Commissioning window opened. Sleep hold active.");
			}
		} else {
			mStayAwakeUntilMs = nowMs + kCommissionWindowPostCloseGraceMs;
			if (kEnableSleepLogs) {
				LOG_WRN("Commissioning window closed. Keeping awake for %u seconds.",
					kCommissionWindowPostCloseGraceMs / 1000);
			}
		}
	}

	const bool holdActive = windowOpen || (mStayAwakeUntilMs > nowMs);
	ApplyThreadTxPower(holdActive ? kCommissioningThreadTxPowerDbm : kPostCommissionThreadTxPowerDbm,
			   holdActive ? "commissioning hold" : "post-commission policy");

	if (holdActive && (nowMs - mLastAwakeKickMs) >= kCommissionAwakeKickPeriodMs) {
		Server::GetInstance().GetICDManager().OnNetworkActivity();
		mLastAwakeKickMs = nowMs;
	}

	if (kEnableDiagnosticMode && IsCommissioned() && mThreadDetached && mThreadDetachedSinceMs > 0 &&
	    (nowMs - mThreadDetachedSinceMs) > kDetachedRebootThresholdMs) {
		LOG_ERR("Thread detached for %u seconds while commissioned; rebooting",
			static_cast<unsigned int>((nowMs - mThreadDetachedSinceMs) / 1000));
		sys_reboot(SYS_REBOOT_COLD);
	}

	MaybeLogAndPersistHealthSnapshot();
}

void AppTask::ApplyThreadTxPower(int8_t txPowerDbm, const char *context)
{
	if (mAppliedThreadTxPowerDbm == txPowerDbm) {
		return;
	}

	ThreadStackMgr().LockThreadStack();
	otInstance *instance = openthread_get_default_instance();
	otError err = OT_ERROR_INVALID_STATE;

	if (instance != nullptr) {
		err = otPlatRadioSetTransmitPower(instance, txPowerDbm);
	}

	ThreadStackMgr().UnlockThreadStack();

	if (err == OT_ERROR_NONE) {
		LOG_WRN("Thread TX power set to %d dBm (%s)", txPowerDbm, context);
		mAppliedThreadTxPowerDbm = txPowerDbm;
	} else if (kEnableSleepLogs) {
		LOG_WRN("Thread TX power change failed: %d (%s)", err, context);
	}
}

void AppTask::DiagOnBoot()
{
	if (!kEnableDiagnosticMode) {
		return;
	}

	DiagLoadContext loaded;
	(void)settings_load_subtree_direct("tinyenv/diag", DiagLoadCb, &loaded);

	mDiagBootCount = loaded.bootCount;
	mDiagWdtResetCount = loaded.wdtResetCount;
	mDiagThreadDetachCount = loaded.threadDetachCount;
	mDiagThreadReattachCount = loaded.threadReattachCount;
	mDiagSensorFailureCount = loaded.sensorFailureCount;
	mDiagAdcFailureCount = loaded.adcFailureCount;
	mDiagLastResetReas = loaded.lastResetReas;

	const uint32_t resetreas = nrf_power_resetreas_get(NRF_POWER);
	nrf_power_resetreas_clear(NRF_POWER, resetreas);

	++mDiagBootCount;
	(void)SaveDiagValue(kDiagKeyBootCount, mDiagBootCount);
	(void)SaveDiagValue(kDiagKeyLastResetReas, resetreas);
	mDiagLastResetReas = resetreas;

	if ((resetreas & NRF_POWER_RESETREAS_DOG_MASK) != 0U) {
		++mDiagWdtResetCount;
		(void)SaveDiagValue(kDiagKeyWdtResetCount, mDiagWdtResetCount);
	}

	LOG_WRN("Diag boot: count=%u resetreas=0x%08x wdt_resets=%u", mDiagBootCount, resetreas,
		mDiagWdtResetCount);
}

void AppTask::DiagInitWatchdog()
{
	if (!kEnableDiagnosticMode || sWdtDev == nullptr || !device_is_ready(sWdtDev)) {
		return;
	}

	struct wdt_timeout_cfg timeout_cfg = {};
	timeout_cfg.flags = WDT_FLAG_RESET_SOC;
	timeout_cfg.window.min = 0U;
	timeout_cfg.window.max = CONFIG_TINYENV_DIAG_WATCHDOG_TIMEOUT_SEC * 1000U;
	timeout_cfg.callback = nullptr;

	mWdtChannel = wdt_install_timeout(sWdtDev, &timeout_cfg);
	if (mWdtChannel < 0) {
		LOG_ERR("Diag watchdog install failed: %d", mWdtChannel);
		mWdtChannel = -1;
		return;
	}

	int err = wdt_setup(sWdtDev, 0);
	if (err != 0) {
		LOG_ERR("Diag watchdog setup failed: %d", err);
		mWdtChannel = -1;
		return;
	}

	LOG_WRN("Diag watchdog enabled: %u seconds", CONFIG_TINYENV_DIAG_WATCHDOG_TIMEOUT_SEC);
}

void AppTask::DiagFeedWatchdog()
{
	if (!kEnableDiagnosticMode || mWdtChannel < 0 || sWdtDev == nullptr) {
		return;
	}

	(void)wdt_feed(sWdtDev, mWdtChannel);
}

void AppTask::DiagOnThreadDetached()
{
	if (!kEnableDiagnosticMode) {
		return;
	}

	++mDiagThreadDetachCount;
	(void)SaveDiagValue(kDiagKeyThreadDetachCount, mDiagThreadDetachCount);
}

void AppTask::DiagOnThreadReattached()
{
	if (!kEnableDiagnosticMode) {
		return;
	}

	++mDiagThreadReattachCount;
	(void)SaveDiagValue(kDiagKeyThreadReattachCount, mDiagThreadReattachCount);
}

void AppTask::DiagOnSensorReadFailure()
{
	if (!kEnableDiagnosticMode) {
		return;
	}

	++mDiagSensorFailureCount;
	(void)SaveDiagValue(kDiagKeySensorFailureCount, mDiagSensorFailureCount);
}

void AppTask::DiagOnAdcReadFailure()
{
	if (!kEnableDiagnosticMode) {
		return;
	}

	++mDiagAdcFailureCount;
	(void)SaveDiagValue(kDiagKeyAdcFailureCount, mDiagAdcFailureCount);
}

void AppTask::MaybeLogAndPersistHealthSnapshot()
{
	if (!kEnableDiagnosticMode) {
		return;
	}

	const int64_t nowMs = k_uptime_get();
	if (mLastHealthSnapshotMs != 0 && (nowMs - mLastHealthSnapshotMs) < kDiagSnapshotIntervalMs) {
		return;
	}

	mLastHealthSnapshotMs = nowMs;
	const uint32_t uptimeSec = static_cast<uint32_t>(nowMs / 1000);
	(void)SaveDiagValue(kDiagKeyLastUptimeSec, uptimeSec);
	(void)SaveDiagValue(kDiagKeyLastThreadRole, static_cast<uint32_t>(mLastThreadRole));

	LOG_WRN("Diag snapshot: up=%us role=%s detach=%u reattach=%u sensor_fail=%u adc_fail=%u",
		uptimeSec, ThreadRoleToString(mLastThreadRole), mDiagThreadDetachCount,
		mDiagThreadReattachCount, mDiagSensorFailureCount, mDiagAdcFailureCount);
}

static uint8_t VoltsToPercent(float v)
{
	if (v >= 4.14f)
		return 100;
	if (v <= 3.00f)
		return 0;

	struct Vp {
		float v;
		uint8_t p;
	};
	static constexpr Vp kCurve[] = {
		{4.14f, 100}, {4.10f, 95}, {4.00f, 85}, {3.90f, 75}, {3.80f, 65}, {3.70f, 50},
		{3.60f, 35},  {3.50f, 20}, {3.40f, 10}, {3.30f, 5},  {3.20f, 2},  {3.00f, 0},
	};

	for (size_t i = 0; i + 1 < (sizeof(kCurve) / sizeof(kCurve[0])); ++i) {
		const Vp hi = kCurve[i];
		const Vp lo = kCurve[i + 1];
		if (v <= hi.v && v >= lo.v) {
			const float t = (v - lo.v) / (hi.v - lo.v);
			const float p = lo.p + t * (hi.p - lo.p);
			return static_cast<uint8_t>(lroundf(p));
		}
	}
	return 0;
}

static float ReadBatteryVoltsPlaceholder()
{
	/* Placeholder used if ADC init/read fails. */
	const float vbat = kPlaceholderBatteryVolts;
	return vbat * kBatteryGain;
}

static bool InitBatterySense()
{
	static bool sInit = false;
	static bool sReady = false;

	if (sInit) {
		return sReady;
	}
	sInit = true;

	if (!device_is_ready(sAdcDev)) {
		LOG_ERR("ADC not ready");
		return false;
	}
	if (!device_is_ready(sGpioDev)) {
		LOG_ERR("GPIO not ready");
		return false;
	}

	int err = gpio_pin_configure(sGpioDev, kVbatEnablePin, GPIO_OUTPUT_INACTIVE);
	if (err) {
		LOG_ERR("VBAT enable pin config failed: %d", err);
		return false;
	}
	/* VBAT sense enable is active-low (sink). */
	gpio_pin_set(sGpioDev, kVbatEnablePin, 1);

	adc_channel_cfg channel_cfg = {};
	channel_cfg.gain = ADC_GAIN_1_6;
	channel_cfg.reference = ADC_REF_INTERNAL;
	channel_cfg.acquisition_time = ADC_ACQ_TIME_DEFAULT;
	channel_cfg.channel_id = kVbatAdcChannelId;
	channel_cfg.input_positive = kVbatAdcInput;

	err = adc_channel_setup(sAdcDev, &channel_cfg);
	if (err) {
		LOG_ERR("ADC channel setup failed: %d", err);
		return false;
	}

	sReady = true;
	return true;
}

static float ReadBatteryVolts()
{
	if (!InitBatterySense()) {
		return ReadBatteryVoltsPlaceholder();
	}

	uint32_t raw_sum = 0;

	gpio_pin_set(sGpioDev, kVbatEnablePin, 0);
	k_sleep(K_MSEC(2));

	for (uint8_t i = 0; i < kBatterySampleCount; ++i) {
		int16_t raw = 0;
		adc_sequence sequence = {};
		sequence.channels = BIT(kVbatAdcChannelId);
		sequence.buffer = &raw;
		sequence.buffer_size = sizeof(raw);
		sequence.resolution = kAdcResolution;

		const int err = adc_read(sAdcDev, &sequence);
		if (err) {
			gpio_pin_set(sGpioDev, kVbatEnablePin, 1);
			LOG_ERR("ADC read failed: %d", err);
			AppTask::Instance().DiagOnAdcReadFailure();
			return ReadBatteryVoltsPlaceholder();
		}

		if (raw > 0) {
			raw_sum += static_cast<uint32_t>(raw);
		}

		if (i + 1 < kBatterySampleCount) {
			k_sleep(K_MSEC(kBatterySampleDelayMs));
		}
	}

	gpio_pin_set(sGpioDev, kVbatEnablePin, 1);

	const float full_scale = kAdcRefVolts / kAdcGainVal;
	const float raw_avg = static_cast<float>(raw_sum) / kBatterySampleCount;
	const float v_in = (raw_avg / ((1 << kAdcResolution) - 1)) * full_scale;
	const float vbat = v_in * kVbatDividerRatio * kBatteryGain;

	return vbat;
}

bool AppTask::UpdateSensorReadings(bool force)
{
	const bool commissioned = IsCommissioned();
	const int64_t now_ms = k_uptime_get();

	if (commissioned != mWasCommissioned) {
		mWasCommissioned = commissioned;
		mCommissionedAtMs = commissioned ? now_ms : 0;
	}

	if (!force && !commissioned) {
		return false;
	}

	if (!force && mCommissionedAtMs > 0 && (now_ms - mCommissionedAtMs) < kCommissionGraceMs) {
		return false;
	}

	if (!mShtReady) {
		return false;
	}

	if (sensor_sample_fetch(mSht4x) != 0) {
		DiagOnSensorReadFailure();
		VLOG_DBG("SHT4x sample fetch failed");
		return false;
	}

	sensor_value temp_sv;
	sensor_value rh_sv;
	if (sensor_channel_get(mSht4x, SENSOR_CHAN_AMBIENT_TEMP, &temp_sv) != 0 ||
	    sensor_channel_get(mSht4x, SENSOR_CHAN_HUMIDITY, &rh_sv) != 0) {
		DiagOnSensorReadFailure();
		VLOG_DBG("SHT4x channel read failed");
		return false;
	}

	const double temp_c = sensor_value_to_double(&temp_sv);
	const double rh = sensor_value_to_double(&rh_sv);

	mCurrentTemperature = static_cast<int16_t>(lround(temp_c * 100.0));
	mCurrentHumidity = static_cast<uint16_t>(lround(rh * 100.0));

	static uint32_t sShtLogCount = 0;
	++sShtLogCount;
	if (kEnableSensorLogs && (sShtLogCount == 1 || (sShtLogCount % 10) == 0)) {
		LOG_WRN("SHT4x sample: %.2f C, %.2f %%RH", temp_c, rh);
	}

	return true;
}

void AppTask::UpdateMatterAttributes()
{
	Protocols::InteractionModel::Status status =
		Clusters::TemperatureMeasurement::Attributes::MeasuredValue::Set(
			kTemperatureSensorEndpointId, GetCurrentTemperature());
	if (status != Protocols::InteractionModel::Status::Success) {
		LOG_ERR("Updating temperature measurement failed %x", to_underlying(status));
	}

	status = Clusters::RelativeHumidityMeasurement::Attributes::MeasuredValue::Set(
		kTemperatureSensorEndpointId, GetCurrentHumidity());
	if (status != Protocols::InteractionModel::Status::Success) {
		LOG_ERR("Updating humidity measurement failed %x", to_underlying(status));
	}

	const float vbat = ReadBatteryVolts();
	const uint32_t mv = static_cast<uint32_t>(lroundf(vbat * 1000.0f));
	const uint8_t pct = VoltsToPercent(vbat);
	const uint8_t half_pct = (pct >= 100) ? 200 : static_cast<uint8_t>(pct * 2);

	Clusters::PowerSource::Attributes::Status::Set(kTemperatureSensorEndpointId,
						       Clusters::PowerSource::PowerSourceStatusEnum::kActive);
	Clusters::PowerSource::Attributes::BatPresent::Set(kTemperatureSensorEndpointId, true);
	Clusters::PowerSource::Attributes::BatReplaceability::Set(
		kTemperatureSensorEndpointId, Clusters::PowerSource::BatReplaceabilityEnum::kUserReplaceable);
	Clusters::PowerSource::Attributes::BatChargeLevel::Set(
		kTemperatureSensorEndpointId, Clusters::PowerSource::BatChargeLevelEnum::kOk);
	Clusters::PowerSource::Attributes::BatVoltage::Set(kTemperatureSensorEndpointId, mv);
	Clusters::PowerSource::Attributes::BatPercentRemaining::Set(kTemperatureSensorEndpointId, half_pct);

	static uint32_t sBatteryLogCount = 0;
	++sBatteryLogCount;
	if (kEnableSensorLogs && (sBatteryLogCount == 1 || (sBatteryLogCount % 10) == 0)) {
		LOG_WRN("Battery sample: %.3f V (%u%%)", static_cast<double>(vbat), pct);
	}

	VLOG_DBG("Sensor update: temp=%d, rh=%u, vbat=%.3fV (%u%%)",
		 GetCurrentTemperature(), GetCurrentHumidity(), vbat, pct);
}

void AppTask::HandleThreadStateChange(otChangedFlags flags)
{
	ThreadStackMgr().LockThreadStack();
	otInstance *otInstance = openthread_get_default_instance();

	if (otInstance == nullptr) {
		ThreadStackMgr().UnlockThreadStack();
		return;
	}

	if ((flags & OT_CHANGED_THREAD_ROLE) != 0) {
		const otDeviceRole role = otThreadGetDeviceRole(otInstance);
		if (role != mLastThreadRole) {
			LOG_WRN("Thread role: %s -> %s", ThreadRoleToString(mLastThreadRole), ThreadRoleToString(role));
			if (role == OT_DEVICE_ROLE_DETACHED && !mThreadDetached) {
				mThreadDetached = true;
				mThreadDetachedSinceMs = k_uptime_get();
				DiagOnThreadDetached();
			} else if (role != OT_DEVICE_ROLE_DETACHED && mThreadDetached) {
				mThreadDetached = false;
				mThreadDetachedSinceMs = 0;
				DiagOnThreadReattached();
			}
			mLastThreadRole = role;
		}
	}

	const bool checkParent = (flags & (OT_CHANGED_THREAD_ROLE | OT_CHANGED_THREAD_RLOC_ADDED |
					   OT_CHANGED_THREAD_RLOC_REMOVED | OT_CHANGED_THREAD_PARTITION_ID)) != 0;
	if (checkParent) {
		const otDeviceRole role = otThreadGetDeviceRole(otInstance);
		if (role == OT_DEVICE_ROLE_CHILD) {
			otRouterInfo parentInfo;
			if (otThreadGetParentInfo(otInstance, &parentInfo) == OT_ERROR_NONE) {
				const uint16_t parentRloc = parentInfo.mRloc16;
				if (!mHasLastParent || mLastParentRloc16 != parentRloc) {
					LOG_WRN("Thread parent RLOC16: 0x%04x", parentRloc);
					mLastParentRloc16 = parentRloc;
					mHasLastParent = true;
				}
			}
		} else if (mHasLastParent) {
			LOG_WRN("Thread parent cleared (role=%s)", ThreadRoleToString(role));
			mHasLastParent = false;
			mLastParentRloc16 = 0;
		}
	}

	ThreadStackMgr().UnlockThreadStack();
}
