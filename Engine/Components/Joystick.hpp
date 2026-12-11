/**
 *  Joystick.hpp
 *  ONScripter-RU
 *
 *  SDL based gamepad mapping.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#pragma once

#include "External/Compatibility.hpp"
#include "Engine/Components/Base.hpp"
#include "Engine/Core/InputAction.hpp"

#include "Support/SDLCompat.hpp"

#if !defined(USE_LIBUSB) && (defined(LINUX) || defined(WIN32) || defined(MACOSX))
#define USE_LIBUSB 1
#include <libusb-1.0/libusb.h>
#endif

#include <array>
#include <unordered_map>
#include <vector>
#include <memory>
#include <string>

#include <cstdint>

class NativeController {
protected:
	// Used for bRequest (HID)
	static constexpr int RequestSetReport = 0x9;
	// Used for wValue (higher byte - report type, lower byte - report id)
	static constexpr int ReportTypeInput   = 0x1;
	static constexpr int ReportTypeOutput  = 0x2;
	static constexpr int ReportTypeFeature = 0x3;

public:
	virtual bool init()   = 0;
	virtual void deinit() = 0;
	virtual bool rumble(float /*strength*/, int /*length*/) {
		return false;
	}
	virtual void ping() {}
	virtual ~NativeController() = default;
};

#ifdef USE_LIBUSB

class SteamController : public NativeController {
	static constexpr float PeriodRatio{495483.0};
	libusb_device_handle *handle{nullptr};
	int interface_num{0};

public:
	bool init() override;
	void deinit() override;
	bool rumble(float strength, int length) override;
	static void LIBUSB_CALL completeRumble(libusb_transfer *transfer);
};

class DS3Controller : public NativeController {
	libusb_device_handle *handle{nullptr};
	int interface_num{0};
	uint32_t last_length{0};
	uint32_t completion_time{0};
	static constexpr size_t RumbleLengthL{3};
	static constexpr size_t RumblePowerL{4};
	static constexpr size_t RumbleLengthR{1};
	static constexpr size_t RumblePowerR{2};
	bool configure();

public:
	bool init() override;
	void deinit() override;
	bool rumble(float strength, int length) override;
	static void LIBUSB_CALL completeRumble(libusb_transfer *transfer);
	void ping() override;
};

class DS4Controller : public NativeController {
	libusb_device_handle *handle{nullptr};
	int interface_num{0};
	uint32_t last_length{0};
	uint32_t completion_time{0};
	static constexpr size_t RumblePowerSmall{4};
	static constexpr size_t RumblePowerLarge{5};
	static constexpr size_t LedRed{6};
	static constexpr size_t LedGreen{7};
	static constexpr size_t LedBlue{8};

public:
	bool init() override;
	void deinit() override;
	bool rumble(float strength, int length) override;
	static void LIBUSB_CALL completeRumble(libusb_transfer *transfer);
	void ping() override;
};

#else
struct libusb_context;
#endif

/** A controller input resolved to what it asks for, and whether it is a press or a release. */
struct PadInput {
	InputAction action{InputAction::None};
	bool down{false};
};

class JoystickController : public BaseController {
	enum class RumbleMethod {
		SDL,
		LIBUSB
	};

	struct Info {
		SDL_Joystick *handler{};
		std::array<uint8_t, 16> guid{};
		int prevAxis{-1};
		int prevLeftStickAxis{-1};
		int prevRightStickAxis{-1};
		// Each stick's last X and Y. A stick's direction depends on both, and
		// SDL reports them as separate events.
		std::array<int, 2> leftStick{};
		std::array<int, 2> rightStick{};
		int prevTriggerAxis{-1};
		bool gamepadOwned{false};
	};

	libusb_context *usbContext{nullptr};
	bool usingCustomMapping{false};
	std::unordered_map<SDL_JoystickID, SDL_Haptic *> haptic;
	std::unordered_map<SDL_JoystickID, Info> joystick;
#if ONS_USE_SDL3
	std::unordered_map<SDL_JoystickID, SDL_Gamepad *> gamepads;
#endif
	// The legacy numeric pad-map: raw button number to action. Applies to raw
	// joysticks and SDL gamepads alike, as it always has.
	std::unordered_map<uint8_t, InputAction> customMapping;
	// The named pad-map ("a:advance,start:menu"): SDL gamepad button to action,
	// layered over the defaults so a binding left out keeps its default.
	std::unordered_map<uint8_t, InputAction> gamepadMapping;
	std::vector<std::unique_ptr<NativeController>> nativeControllers;
	RumbleMethod preferredRumbleMethod{RumbleMethod::SDL};

	bool rumbleSDL(float strength, int length);
	bool rumbleLibusb(float strength, int length);
	bool openDevice(SDL_JoystickID id);
	void closeDevice(SDL_JoystickID id);

protected:
	int ownInit() override;
	int ownDeinit() override;

public:
	JoystickController()
	    : BaseController(this) {}
	void provideCustomMapping(const char *mapping);
	void setPreferredRumbleMethod(const std::string &str) {
		if (str == "libusb")
			preferredRumbleMethod = RumbleMethod::LIBUSB;
		else
			preferredRumbleMethod = RumbleMethod::SDL;
	}
	bool rumble(float strength, int length);
	void handleDeviceAdded(SDL_JoystickID id);
	void handleDeviceRemoved(SDL_JoystickID id);
	bool isGamepadActive(SDL_JoystickID id) const;
	bool hasDevice() const { return !joystick.empty(); }
	// The right stick of a gamepad, outside its dead zone, as -1..1 on each
	// axis. It steers the pointer rather than standing for directions.
	bool pointerStick(float &x, float &y) const;
	InputAction transButton(uint8_t button, SDL_JoystickID id);
	InputAction transHat(uint8_t button, SDL_JoystickID id);
	PadInput transAxis(SDL_JoyAxisEvent &axisEvent);
#if ONS_USE_SDL3
	InputAction transGamepadButton(uint8_t button, SDL_JoystickID id);
	PadInput transGamepadAxis(SDL_GamepadAxisEvent &axisEvent);
#endif
	libusb_context *getUsbContext();
	void handleUsbEvents();
	bool needsPolling() const { return !nativeControllers.empty(); }
};

extern JoystickController joyCtrl;
