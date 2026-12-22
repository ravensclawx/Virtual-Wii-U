// Host game controllers (src/app/controls.cpp): two SDL3 virtual gamepads stand in for real ones. Checks the
// default bindings by place, analog sticks with the dead zone, keys beside them, the three emulated controllers,
// a controller named as an emulated one's device, rumble back to the host controller, motion sensors, hot-unplug,
// "press a button" (CaptureHostPad), names, and the bindings kept in settings.ini and in profiles.
#include "app/controls.h"
#include "app/input.h"
#include "app/prefs.h"
#include "gamepad/buttons.h"
#include "remote/wii_remote.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "host_pad_check: FAILED line %d: %s\n", __LINE__, #cond); g_failures++; } } while (0)

struct Virtual {
    SDL_JoystickID id = 0;
    SDL_Joystick* joy = nullptr;
    std::string guid;
    Uint16 low = 0, high = 0;
    int rumbles = 0;
    bool sensors = false;
};

bool SDLCALL OnRumble(void* user, Uint16 low, Uint16 high) {
    auto* v = static_cast<Virtual*>(user);
    v->low = low; v->high = high; v->rumbles++;
    return true;
}
bool SDLCALL OnSensors(void* user, bool on) { static_cast<Virtual*>(user)->sensors = on; return true; }

bool Attach(Virtual& v, Uint16 product, const char* name, bool withSensors) {
    static const SDL_VirtualJoystickSensorDesc sensors[2] = { { SDL_SENSOR_ACCEL, 100.0f }, { SDL_SENSOR_GYRO, 100.0f } };
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.vendor_id = 0x1209;
    desc.product_id = product;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.nsensors = withSensors ? 2 : 0;
    desc.sensors = withSensors ? sensors : nullptr;
    desc.name = name;
    desc.userdata = &v;
    desc.Rumble = OnRumble;
    desc.SetSensorsEnabled = OnSensors;
    v.id = SDL_AttachVirtualJoystick(&desc);
    if (!v.id) { std::fprintf(stderr, "host_pad_check: no virtual joystick: %s\n", SDL_GetError()); return false; }
    v.joy = SDL_OpenJoystick(v.id);
    char text[64] = {};
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(v.id), text, int(sizeof text));
    v.guid = text;
    // Triggers at rest (a virtual gamepad's trigger axes run over the whole range).
    SDL_SetJoystickVirtualAxis(v.joy, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MIN);
    SDL_SetJoystickVirtualAxis(v.joy, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MIN);
    return v.joy != nullptr;
}

void Button(Virtual& v, SDL_GamepadButton b, bool down) { SDL_SetJoystickVirtualButton(v.joy, int(b), down); }
void Axis(Virtual& v, SDL_GamepadAxis a, int value) { SDL_SetJoystickVirtualAxis(v.joy, int(a), Sint16(std::clamp(value, -32768, 32767))); }

bool Near(float a, float b, float within = 0.01f) { return std::fabs(a - b) <= within; }

} // namespace

int main() {
    // Settings in a folder of their own.
    namespace fs = std::filesystem;
    const fs::path home = fs::temp_directory_path() / ("vwu-host-pad-check-" + std::to_string(SDL_GetTicksNS()));
    fs::create_directories(home);
#if defined(_WIN32)
    _putenv_s("APPDATA", home.string().c_str());
#else
    setenv("XDG_CONFIG_HOME", home.string().c_str(), 1);
#endif
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI, "0");   // only the virtual controllers, as far as can be helped

    using namespace app;
    // Controls starts SDL's gamepad subsystem itself.
    CHECK(ListHostPads().empty() || true);
    CHECK(SDL_WasInit(SDL_INIT_GAMEPAD) != 0);
    const size_t before = ListHostPads().size();

    Virtual one, two;
    if (!Attach(one, 0x0101, "Virtual pad one", true) || !Attach(two, 0x0102, "Virtual pad two", false)) return 1;
    CHECK(one.guid != two.guid);

    Controls controls;
    InputConfig cfg;   // the defaults
    cfg.active = EmulatedController::GamePad;
    controls.SetConfig(cfg);
    PointerState away;
    controls.Update(nullptr, away);

    const auto pads = ListHostPads();
    CHECK(pads.size() == before + 2);
    bool sawOne = false;
    for (const HostPad& p : pads) if (p.id == one.guid && p.name == "Virtual pad one") sawOne = true;
    CHECK(sawOne);
    CHECK(one.sensors);   // switched on when opened

    auto step = [&](const bool* keys = nullptr) { controls.Update(keys, away); };

    // ---- GamePad: buttons by place
    step();
    CHECK(controls.GamePad().buttons == 0);
    CHECK(controls.GamePad().lx == 0 && controls.GamePad().ly == 0);
    Button(one, SDL_GAMEPAD_BUTTON_EAST, true);
    Button(one, SDL_GAMEPAD_BUTTON_SOUTH, true);
    Button(one, SDL_GAMEPAD_BUTTON_START, true);
    Button(one, SDL_GAMEPAD_BUTTON_LEFT_STICK, true);
    Axis(one, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 32767);
    step();
    CHECK(controls.GamePad().buttons == (GAMEPAD_BUTTON_A | GAMEPAD_BUTTON_B | GAMEPAD_BUTTON_PLUS | GAMEPAD_BUTTON_ZR));
    CHECK(controls.GamePad().l3 && !controls.GamePad().r3);
    Button(one, SDL_GAMEPAD_BUTTON_EAST, false);
    Button(one, SDL_GAMEPAD_BUTTON_SOUTH, false);
    Button(one, SDL_GAMEPAD_BUTTON_START, false);
    Button(one, SDL_GAMEPAD_BUTTON_LEFT_STICK, false);
    Axis(one, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, -32768);
    // The second controller drives it as well (any controller, by default).
    Button(two, SDL_GAMEPAD_BUTTON_NORTH, true);
    step();
    CHECK(controls.GamePad().buttons == GAMEPAD_BUTTON_X);
    Button(two, SDL_GAMEPAD_BUTTON_NORTH, false);

    // ---- GamePad: sticks in proportion, the dead zone, up positive
    Axis(one, SDL_GAMEPAD_AXIS_LEFTX, 32767);
    Axis(one, SDL_GAMEPAD_AXIS_LEFTY, 0);
    step();
    CHECK(Near(controls.GamePad().lx, 1.0f) && Near(controls.GamePad().ly, 0.0f));
    Axis(one, SDL_GAMEPAD_AXIS_LEFTX, 0);
    Axis(one, SDL_GAMEPAD_AXIS_LEFTY, -16384);   // half way up
    step();
    const float half = controls.GamePad().ly;
    CHECK(half > 0.3f && half < 0.5f && Near(controls.GamePad().lx, 0.0f));
    Axis(one, SDL_GAMEPAD_AXIS_LEFTY, 3000);      // within the dead zone
    step();
    CHECK(controls.GamePad().ly == 0.0f);
    Axis(one, SDL_GAMEPAD_AXIS_LEFTY, 0);
    Axis(one, SDL_GAMEPAD_AXIS_RIGHTX, -23170);   // a diagonal, full travel: round, not past 1
    Axis(one, SDL_GAMEPAD_AXIS_RIGHTY, 23170);
    step();
    CHECK(controls.GamePad().rx < -0.6f && controls.GamePad().ry < -0.6f);
    CHECK(std::hypot(controls.GamePad().rx, controls.GamePad().ry) <= 1.001f);
    Axis(one, SDL_GAMEPAD_AXIS_RIGHTX, 0);
    Axis(one, SDL_GAMEPAD_AXIS_RIGHTY, 0);

    // ---- Keys beside the controllers: still the full travel
    std::unique_ptr<bool[]> keys(new bool[SDL_SCANCODE_COUNT]());
    keys[cfg.gamepad.keys[pad_ctrl::LStickLeft]] = true;
    keys[cfg.gamepad.keys[pad_ctrl::A]] = true;
    step(keys.get());
    CHECK(controls.GamePad().lx == -1.0f && (controls.GamePad().buttons & GAMEPAD_BUTTON_A));
    keys[cfg.gamepad.keys[pad_ctrl::LStickLeft]] = false;
    keys[cfg.gamepad.keys[pad_ctrl::A]] = false;
    step(keys.get());
    CHECK(controls.GamePad().lx == 0.0f && controls.GamePad().buttons == 0);

    // ---- Off: drives nothing
    controls.SetHostPadsEnabled(false);
    Button(one, SDL_GAMEPAD_BUTTON_EAST, true);
    step();
    CHECK(controls.GamePad().buttons == 0);
    controls.SetHostPadsEnabled(true);
    step();
    CHECK(controls.GamePad().buttons == GAMEPAD_BUTTON_A);
    Button(one, SDL_GAMEPAD_BUTTON_EAST, false);

    // ---- GamePad motion from the controller's sensors (SDL axes: right, top of its face, towards the person)
    {
        const float acc[3] = { 0.0f, 9.80665f, 0.0f }, gyro[3] = { 0.5f, 0.0f, -0.25f };
        SDL_SendJoystickVirtualSensorData(one.joy, SDL_SENSOR_ACCEL, SDL_GetTicksNS(), acc, 3);
        SDL_SendJoystickVirtualSensorData(one.joy, SDL_SENSOR_GYRO, SDL_GetTicksNS(), gyro, 3);
        step();
        float a[3], r[3];
        CHECK(controls.HostMotion(a, r));
        CHECK(Near(a[0], 0) && Near(a[1], 1) && Near(a[2], 0));
        CHECK(Near(r[0], 0.5f) && Near(r[1], 0) && Near(r[2], -0.25f));
    }

    // ---- Pro Controller: ±1000 sticks, its button bits
    remote::Hands& pro = remote::TheHands(remote::Kind::Pro);
    cfg.active = EmulatedController::ProController;
    controls.SetConfig(cfg);
    Button(one, SDL_GAMEPAD_BUTTON_EAST, true);
    Button(one, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, true);
    Axis(one, SDL_GAMEPAD_AXIS_LEFTY, -32768);
    Axis(one, SDL_GAMEPAD_AXIS_RIGHTX, 32767);
    step();
    CHECK(pro.pro.load() == (remote::kProA | remote::kProL));
    CHECK(pro.ly.load() == 1000 && pro.lx.load() == 0 && pro.rx.load() == 1000);
    cfg.pro.classic = 1;
    controls.SetConfig(cfg);
    step();
    auto& classic = remote::TheHands();
    CHECK(classic.extension == remote::Extension::Classic && classic.pro == (remote::kProA | remote::kProL));
    CHECK(pro.pro == 0 && pro.rx == 0 && classic.rx == 1000);
    cfg.pro.classic = 2;
    controls.SetConfig(cfg);
    step();
    CHECK(classic.extension == remote::Extension::ClassicPro);
    cfg.pro.classic = 0;
    controls.SetConfig(cfg);
    step();
    CHECK(classic.pro == 0 && classic.rx == 0 && pro.rx == 1000);
    CHECK(controls.GamePad().buttons == 0);   // the GamePad is not in use and names no controller
    {
        float a[3], r[3];
        CHECK(!controls.HostMotion(a, r));
    }
    Button(one, SDL_GAMEPAD_BUTTON_EAST, false);
    Button(one, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, false);
    Axis(one, SDL_GAMEPAD_AXIS_LEFTY, 0);
    Axis(one, SDL_GAMEPAD_AXIS_RIGHTX, 0);
    step();
    CHECK(pro.pro.load() == 0 && pro.ly.load() == 0 && pro.rx.load() == 0);

    // Rumble back to the controller driving it
    one.rumbles = 0;
    remote::TheFeedback(remote::Kind::Pro).rumble.store(true);
    step();
    CHECK(one.rumbles > 0 && (one.low || one.high));
    remote::TheFeedback(remote::Kind::Pro).rumble.store(false);
    step();
    CHECK(one.low == 0 && one.high == 0);

    // ---- Wii Remote, sideways, with a Nunchuk's controls
    remote::Hands& hands = remote::TheHands();
    cfg.active = EmulatedController::WiiRemote;
    controls.SetConfig(cfg);
    Button(one, SDL_GAMEPAD_BUTTON_EAST, true);       // 2
    Button(one, SDL_GAMEPAD_BUTTON_DPAD_UP, true);    // the remote's Right, held sideways
    Axis(one, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 32767);  // the Nunchuk's Z
    Axis(one, SDL_GAMEPAD_AXIS_LEFTX, -32768);        // its stick
    step();
    CHECK(hands.buttons.load() == (remote::kTwo | remote::kRight | remote::kZ));
    CHECK(hands.nx.load() == -1000 && hands.ny.load() == 0);
    Button(one, SDL_GAMEPAD_BUTTON_EAST, false);
    Button(one, SDL_GAMEPAD_BUTTON_DPAD_UP, false);
    Axis(one, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, -32768);
    Axis(one, SDL_GAMEPAD_AXIS_LEFTX, 0);
    // Its acceleration from the host controller's: lying flat, 1 g out of its face
    step();
    CHECK(hands.buttons.load() == 0 && hands.nx.load() == 0);
    CHECK(hands.ax.load() == 0 && hands.ay.load() == 0 && hands.az.load() == 1000);
    {
        const float acc[3] = { 9.80665f, 0.0f, 0.0f };   // tipped: gravity along the controller's right
        SDL_SendJoystickVirtualSensorData(one.joy, SDL_SENSOR_ACCEL, SDL_GetTicksNS(), acc, 3);
        step();
        CHECK(hands.ay.load() == 1000 && hands.ax.load() == 0 && hands.az.load() == 0);   // sideways: its back end
    }
    // Shake (R) overrides it
    Button(one, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, true);
    step();
    CHECK(std::abs(hands.ax.load()) == 2200);
    Button(one, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, false);
    step();
    CHECK(hands.ay.load() == 1000);   // back to the sensor
    // The remote's rumble
    remote::TheFeedback(remote::Kind::Remote).rumble.store(true);
    step();
    CHECK(one.high != 0);
    remote::TheFeedback(remote::Kind::Remote).rumble.store(false);
    step();
    CHECK(one.high == 0);
    // A controller that stops driving it leaves it at rest
    cfg.active = EmulatedController::GamePad;
    controls.SetConfig(cfg);
    step();
    CHECK(hands.ax.load() == 0 && hands.ay.load() == 0 && hands.az.load() == 1000);

    // ---- Each emulated controller its own host controller: two players at once
    cfg.active = EmulatedController::GamePad;
    cfg.gamepad.device = one.guid;
    cfg.pro.device = two.guid;
    controls.SetConfig(cfg);
    Button(two, SDL_GAMEPAD_BUTTON_EAST, true);
    step();
    CHECK(controls.GamePad().buttons == 0);
    CHECK(pro.pro.load() == remote::kProA);
    Button(one, SDL_GAMEPAD_BUTTON_WEST, true);
    step();
    CHECK(controls.GamePad().buttons == GAMEPAD_BUTTON_Y && pro.pro.load() == remote::kProA);
    Button(one, SDL_GAMEPAD_BUTTON_WEST, false);
    Button(two, SDL_GAMEPAD_BUTTON_EAST, false);
    step();
    CHECK(controls.GamePad().buttons == 0 && pro.pro.load() == 0);
    // "Any" for the one in use leaves out a controller another names
    cfg.gamepad.device.clear();
    controls.SetConfig(cfg);
    Button(two, SDL_GAMEPAD_BUTTON_EAST, true);
    step();
    CHECK(controls.GamePad().buttons == 0 && pro.pro.load() == remote::kProA);
    Button(two, SDL_GAMEPAD_BUTTON_EAST, false);
    step();

    // ---- Press a button (the input window)
    {
        PadBind b;
        std::string from;
        while (CaptureHostPad(b)) {}             // whatever was pending
        CHECK(!CaptureHostPad(b));
        Button(two, SDL_GAMEPAD_BUTTON_NORTH, true);
        CHECK(CaptureHostPad(b, from));
        CHECK(b.kind == PadBind::Button && b.index == SDL_GAMEPAD_BUTTON_NORTH && from == two.guid);
        CHECK(!CaptureHostPad(b));                // still held: not again
        Button(two, SDL_GAMEPAD_BUTTON_NORTH, false);
        CHECK(!CaptureHostPad(b));
        Axis(one, SDL_GAMEPAD_AXIS_RIGHTY, -30000);
        CHECK(CaptureHostPad(b, from));
        CHECK(b.kind == PadBind::AxisMinus && b.index == SDL_GAMEPAD_AXIS_RIGHTY && from == one.guid);
        Axis(one, SDL_GAMEPAD_AXIS_RIGHTY, 0);
        Axis(one, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 32767);
        CHECK(CaptureHostPad(b));
        CHECK(b.kind == PadBind::AxisPlus && b.index == SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
        Axis(one, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, -32768);
        CHECK(!CaptureHostPad(b));
    }

    // ---- Names
    CHECK(PadBindName(PadBind{ PadBind::Button, uint8_t(SDL_GAMEPAD_BUTTON_EAST) }) == "A");
    CHECK(PadBindName(PadBind{ PadBind::AxisMinus, uint8_t(SDL_GAMEPAD_AXIS_LEFTY) }) == "Left Stick Up");
    CHECK(PadBindName(PadBind{ PadBind::AxisPlus, uint8_t(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) }) == "ZR");
    CHECK(PadBindName(PadBind{}).empty());
    CHECK(!PadBindName(PadBind{ PadBind::Button, uint8_t(SDL_GAMEPAD_BUTTON_EAST) }, one.guid).empty());

    // ---- Settings: kept, read back; files from before host controllers load with the defaults
    {
        InputConfig saved;
        saved.gamepad.pad[pad_ctrl::A] = { PadBind::Button, uint8_t(SDL_GAMEPAD_BUTTON_NORTH) };
        saved.gamepad.pad[pad_ctrl::B] = {};
        saved.gamepad.pad[pad_ctrl::Power] = { PadBind::AxisMinus, uint8_t(SDL_GAMEPAD_AXIS_RIGHTX) };
        saved.gamepad.device = one.guid;
        saved.remote.pad[remote_ctrl::Shake] = { PadBind::AxisPlus, uint8_t(SDL_GAMEPAD_AXIS_LEFT_TRIGGER) };
        saved.Save();
        const InputConfig back = InputConfig::Load();
        CHECK(back.gamepad.pad == saved.gamepad.pad && back.gamepad.device == one.guid);
        CHECK(back.remote.pad == saved.remote.pad && back.remote.device.empty());
        CHECK(back.pro.pad == ControllerConfig::Defaults(EmulatedController::ProController).pad);
        // In the file
#if defined(_WIN32)
        std::ifstream in(home / "Virtual Wii U" / "settings.ini");
#else
        std::ifstream in(home / "virtual-wii-u" / "settings.ini");
#endif
        std::stringstream text; text << in.rdbuf();
        CHECK(text.str().find("Input.GamePad.device=" + one.guid) != std::string::npos);
        CHECK(text.str().find("Input.GamePad.pad=b3,,") != std::string::npos);
        // An old file: no pad, no device
        prefs::Remove("Input.GamePad.pad");
        prefs::Remove("Input.GamePad.device");
        const InputConfig old = InputConfig::Load();
        CHECK(old.gamepad.pad == ControllerConfig::Defaults(EmulatedController::GamePad).pad && old.gamepad.device.empty());
        CHECK(old.gamepad.keys == saved.gamepad.keys);
        // A list shorter than the controls (fewer controls when it was saved) keeps the rest's defaults
        prefs::Set("Input.GamePad.pad", "b0");
        const InputConfig shortList = InputConfig::Load();
        CHECK(shortList.gamepad.pad[pad_ctrl::A] == (PadBind{ PadBind::Button, 0 }));
        CHECK(shortList.gamepad.pad[pad_ctrl::ZR] == ControllerConfig::Defaults(EmulatedController::GamePad).pad[pad_ctrl::ZR]);
        // Rubbish is no binding
        prefs::Set("Input.GamePad.pad", "b99,a*1,x,a+77");
        const InputConfig junk = InputConfig::Load();
        CHECK(junk.gamepad.pad[0].kind == PadBind::None && junk.gamepad.pad[3].kind == PadBind::None);
        // Profiles
        ControllerConfig prof = ControllerConfig::Defaults(EmulatedController::ProController);
        prof.pad[pro_ctrl::A] = { PadBind::Button, uint8_t(SDL_GAMEPAD_BUTTON_SOUTH) };
        prof.device = two.guid;
        CHECK(SaveInputProfile("Couch", prof));
        ControllerConfig loaded;
        CHECK(LoadInputProfile("Couch", EmulatedController::ProController, loaded));
        CHECK(loaded.pad == prof.pad && loaded.device == two.guid && loaded.keys == prof.keys);
        const auto names = ListInputProfiles(EmulatedController::ProController);
        CHECK(names.size() == 1 && names[0] == "Couch");
        CHECK(DeleteInputProfile("Couch", EmulatedController::ProController));
        CHECK(prefs::WithPrefix("Profile.ProController.Couch.").empty());
    }

    // ---- Unplugged
    cfg = InputConfig{};
    cfg.active = EmulatedController::ProController;
    controls.SetConfig(cfg);
    Button(two, SDL_GAMEPAD_BUTTON_EAST, true);
    step();
    CHECK(pro.pro.load() == remote::kProA);
    SDL_CloseJoystick(two.joy);
    SDL_DetachVirtualJoystick(two.id);
    step();
    CHECK(pro.pro.load() == 0);
    CHECK(ListHostPads().size() == before + 1);

    SDL_CloseJoystick(one.joy);
    SDL_DetachVirtualJoystick(one.id);
    step();
    CHECK(ListHostPads().size() == before);
    SDL_Quit();
    std::error_code ec;
    fs::remove_all(home, ec);
    if (g_failures) { std::fprintf(stderr, "host_pad_check: %d failed\n", g_failures); return 1; }
    std::printf("host_pad_check: all passed\n");
    return 0;
}
