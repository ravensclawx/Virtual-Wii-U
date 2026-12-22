#include "app/controls.h"
#include "gamepad/buttons.h"
#include "remote/wii_remote.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <vector>

namespace app {

// ---- The host's game controllers (SDL3 gamepads)
//
// Read by polling: SDL's gamepad and joystick events are switched off (nothing in the program waits for them, and
// with a front end that has no SDL window nobody would take them off SDL's queue), SDL_UpdateGamepads is called
// each turn, and the list of controllers is compared with the last one for those that came and went.
// Host input is taken also while no SDL window has the focus (SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS): the
// front end decides when it is wanted (Controls::SetHostPadsEnabled).

namespace {

// Our choices, not the consoles': a stick nearer its centre than this (of full travel) reads as centred, and the
// rest of its travel is stretched to full; a button bound to an axis is down past kPressAt; "press a button" in
// the input window takes a stick or trigger pushed past kCaptureAt.
constexpr float kDeadZone = 0.15f, kPressAt = 0.4f, kCaptureAt = 0.5f;
constexpr float kStandardGravity = 9.80665f;

struct HostPadState {
    SDL_JoystickID id = 0;
    SDL_Gamepad* pad = nullptr;
    std::string guid, name;
    bool accel = false, gyro = false;
    // "Press a button": what was held at the last call of CaptureHostPad.
    bool baselined = false;
    std::array<bool, SDL_GAMEPAD_BUTTON_COUNT> held{};
    std::array<float, SDL_GAMEPAD_AXIS_COUNT> pushed{};
    // Rumble as last sent.
    bool rumbling = false;
    Uint64 rumbleSent = 0;
};

std::vector<HostPadState> g_pads;
bool g_padsFailed = false;

bool g_padsReady = false;

bool StartPads() {
    if (g_padsReady && SDL_WasInit(SDL_INIT_GAMEPAD)) return true;
    if (g_padsFailed) return false;
    if (g_padsReady) { g_pads.clear(); g_padsReady = false; }   // SDL was shut down under us: its handles are gone
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (!SDL_WasInit(SDL_INIT_GAMEPAD) && !SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        std::fprintf(stderr, "[INPUT] no host game controllers: %s\n", SDL_GetError());
        g_padsFailed = true;
        return false;
    }
    SDL_SetGamepadEventsEnabled(false);
    SDL_SetJoystickEventsEnabled(false);
    g_padsReady = true;
    return true;
}

std::string GuidText(SDL_GUID guid) {
    char text[64] = {};
    SDL_GUIDToString(guid, text, int(sizeof text));
    return text;
}

// Brings the list up to date with what is plugged in, and the controllers' state with what they report.
void RefreshPads() {
    if (!StartPads()) return;
    SDL_UpdateGamepads();
    int count = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&count);
    std::vector<SDL_JoystickID> now(ids, ids + (ids ? count : 0));
    SDL_free(ids);
    for (auto it = g_pads.begin(); it != g_pads.end();) {
        if (std::find(now.begin(), now.end(), it->id) == now.end() || !SDL_GamepadConnected(it->pad)) {
            std::printf("[INPUT] host controller gone: %s\n", it->name.c_str());
            SDL_CloseGamepad(it->pad);
            it = g_pads.erase(it);
        } else {
            ++it;
        }
    }
    bool opened = false;
    for (SDL_JoystickID id : now) {
        if (std::any_of(g_pads.begin(), g_pads.end(), [&](const HostPadState& p) { return p.id == id; })) continue;
        SDL_Gamepad* pad = SDL_OpenGamepad(id);
        if (!pad) continue;
        HostPadState s;
        s.id = id;
        s.pad = pad;
        s.guid = GuidText(SDL_GetGamepadGUIDForID(id));
        const char* name = SDL_GetGamepadName(pad);
        s.name = name && *name ? name : "Game controller";
        if (SDL_GamepadHasSensor(pad, SDL_SENSOR_ACCEL)) s.accel = SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_ACCEL, true);
        if (SDL_GamepadHasSensor(pad, SDL_SENSOR_GYRO)) s.gyro = SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_GYRO, true);
        std::printf("[INPUT] host controller: %s (%s)%s%s\n", s.name.c_str(), s.guid.c_str(),
                    s.accel ? ", accelerometer" : "", s.gyro ? ", gyroscope" : "");
        g_pads.push_back(std::move(s));
        opened = true;
    }
    // A controller that appeared since the last turn has its state only after one more update.
    if (opened) SDL_UpdateGamepads();
}

// How far a binding is pushed on one controller, 0..1.
float BindValue(SDL_Gamepad* pad, const PadBind& b) {
    switch (b.kind) {
        case PadBind::Button:
            return b.index < SDL_GAMEPAD_BUTTON_COUNT && SDL_GetGamepadButton(pad, SDL_GamepadButton(b.index)) ? 1.0f : 0.0f;
        case PadBind::AxisPlus:
        case PadBind::AxisMinus: {
            if (b.index >= SDL_GAMEPAD_AXIS_COUNT) return 0;
            const float v = float(SDL_GetGamepadAxis(pad, SDL_GamepadAxis(b.index))) / 32767.0f;
            return std::clamp(b.kind == PadBind::AxisPlus ? v : -v, 0.0f, 1.0f);
        }
    }
    return 0;
}

// One emulated controller's sources: its keys (only the one in use has them) and the host controllers driving it.
struct Source {
    const ControllerConfig* cfg = nullptr;
    const bool* keys = nullptr;
    std::vector<HostPadState*> pads;

    bool Key(int index) const {
        const int sc = cfg->keys[size_t(index)];
        return keys && sc > 0 && sc < SDL_SCANCODE_COUNT && keys[sc];
    }
    float Value(int index) const {
        float v = Key(index) ? 1.0f : 0.0f;
        const PadBind& b = cfg->pad[size_t(index)];
        if (b.kind != PadBind::None) for (const HostPadState* p : pads) v = std::max(v, BindValue(p->pad, b));
        return v;
    }
    bool Pressed(int index) const { return Value(index) >= kPressAt; }

    // A stick, -1..1 each way (up and right positive): the keys at full travel, plus the host controller pushed
    // furthest, with the dead zone taken out around its centre (round, as the Wii U controllers' gates are).
    void Stick(int up, int down, int left, int right, float& x, float& y) const {
        float px = 0, py = 0, best = 0;
        const ControllerConfig& c = *cfg;
        for (const HostPadState* p : pads) {
            auto v = [&](int i) { return c.pad[size_t(i)].kind == PadBind::None ? 0.0f : BindValue(p->pad, c.pad[size_t(i)]); };
            const float sx = v(right) - v(left), sy = v(up) - v(down);
            const float m = std::hypot(sx, sy);
            if (m > best) { best = m; px = sx; py = sy; }
        }
        if (best < kDeadZone) { px = py = 0; }
        else {
            const float k = std::min(1.0f, (best - kDeadZone) / (1.0f - kDeadZone)) / best;
            px *= k; py *= k;
        }
        x = std::clamp(float(Key(right) - Key(left)) + px, -1.0f, 1.0f);
        y = std::clamp(float(Key(up) - Key(down)) + py, -1.0f, 1.0f);
    }

    // The first driving controller with the sensor, in the controller's own axes as SDL gives them (right, top of
    // its face, towards the person; m/s² and rad/s), false if none.
    bool Sensor(SDL_SensorType type, float out[3]) const {
        for (const HostPadState* p : pads) {
            if (!(type == SDL_SENSOR_ACCEL ? p->accel : p->gyro)) continue;
            if (SDL_GetGamepadSensorData(p->pad, type, out, 3)) return true;
        }
        return false;
    }
};

int Thousandths(float v) { return int(std::lround(v * 1000.0f)); }

void Rumble(HostPadState& p, bool on, Uint16 low, Uint16 high) {
    const Uint64 now = SDL_GetTicks();
    if (on == p.rumbling && (!on || now - p.rumbleSent < 100)) return;
    // While it runs it is renewed every 100 ms for 250 ms, so it stops by itself if the program does.
    SDL_RumbleGamepad(p.pad, on ? low : 0, on ? high : 0, on ? 250 : 0);
    p.rumbling = on;
    p.rumbleSent = now;
}

const char* ButtonName(int b) {
    switch (b) {
        case SDL_GAMEPAD_BUTTON_SOUTH: return "B";
        case SDL_GAMEPAD_BUTTON_EAST: return "A";
        case SDL_GAMEPAD_BUTTON_WEST: return "Y";
        case SDL_GAMEPAD_BUTTON_NORTH: return "X";
        case SDL_GAMEPAD_BUTTON_BACK: return "Back";
        case SDL_GAMEPAD_BUTTON_GUIDE: return "Guide";
        case SDL_GAMEPAD_BUTTON_START: return "Start";
        case SDL_GAMEPAD_BUTTON_LEFT_STICK: return "Left Stick Click";
        case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return "Right Stick Click";
        case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return "L";
        case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return "R";
        case SDL_GAMEPAD_BUTTON_DPAD_UP: return "D-Pad Up";
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return "D-Pad Down";
        case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return "D-Pad Left";
        case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return "D-Pad Right";
        case SDL_GAMEPAD_BUTTON_MISC1: return "Capture";
        case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1: return "Right Paddle 1";
        case SDL_GAMEPAD_BUTTON_LEFT_PADDLE1: return "Left Paddle 1";
        case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2: return "Right Paddle 2";
        case SDL_GAMEPAD_BUTTON_LEFT_PADDLE2: return "Left Paddle 2";
        case SDL_GAMEPAD_BUTTON_TOUCHPAD: return "Touchpad";
        case SDL_GAMEPAD_BUTTON_MISC2: return "Extra 2";
        case SDL_GAMEPAD_BUTTON_MISC3: return "Extra 3";
        case SDL_GAMEPAD_BUTTON_MISC4: return "Extra 4";
        case SDL_GAMEPAD_BUTTON_MISC5: return "Extra 5";
        case SDL_GAMEPAD_BUTTON_MISC6: return "Extra 6";
    }
    return "";
}

std::string AxisName(int a, bool plus) {
    switch (a) {
        case SDL_GAMEPAD_AXIS_LEFTX: return plus ? "Left Stick Right" : "Left Stick Left";
        case SDL_GAMEPAD_AXIS_LEFTY: return plus ? "Left Stick Down" : "Left Stick Up";
        case SDL_GAMEPAD_AXIS_RIGHTX: return plus ? "Right Stick Right" : "Right Stick Left";
        case SDL_GAMEPAD_AXIS_RIGHTY: return plus ? "Right Stick Down" : "Right Stick Up";
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: return plus ? "ZL" : "ZL (released)";
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: return plus ? "ZR" : "ZR (released)";
    }
    return "";
}

} // namespace

std::vector<HostPad> ListHostPads() {
    RefreshPads();
    std::vector<HostPad> out;
    for (const HostPadState& p : g_pads)
        if (std::none_of(out.begin(), out.end(), [&](const HostPad& h) { return h.id == p.guid; }))
            out.push_back({ p.guid, p.name });
    return out;
}

bool CaptureHostPad(PadBind& out, std::string& device) {
    RefreshPads();
    bool found = false;
    for (HostPadState& p : g_pads) {
        std::array<bool, SDL_GAMEPAD_BUTTON_COUNT> held{};
        std::array<float, SDL_GAMEPAD_AXIS_COUNT> pushed{};
        for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; b++) held[size_t(b)] = SDL_GetGamepadButton(p.pad, SDL_GamepadButton(b));
        for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; a++) pushed[size_t(a)] = float(SDL_GetGamepadAxis(p.pad, SDL_GamepadAxis(a))) / 32767.0f;
        if (p.baselined && !found) {
            for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT && !found; b++) {
                if (held[size_t(b)] && !p.held[size_t(b)]) { out = { PadBind::Button, uint8_t(b) }; found = true; }
            }
            for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT && !found; a++) {
                const float v = pushed[size_t(a)], was = p.pushed[size_t(a)];
                if (v >= kCaptureAt && was < kCaptureAt) { out = { PadBind::AxisPlus, uint8_t(a) }; found = true; }
                else if (v <= -kCaptureAt && was > -kCaptureAt) { out = { PadBind::AxisMinus, uint8_t(a) }; found = true; }
            }
            if (found) device = p.guid;
        }
        p.held = held;
        p.pushed = pushed;
        p.baselined = true;
    }
    return found;
}

bool CaptureHostPad(PadBind& out) {
    std::string device;
    return CaptureHostPad(out, device);
}

std::string PadBindName(const PadBind& b) {
    if (b.kind == PadBind::Button) return b.index < SDL_GAMEPAD_BUTTON_COUNT ? ButtonName(b.index) : "";
    if (b.kind == PadBind::AxisPlus || b.kind == PadBind::AxisMinus) return AxisName(b.index, b.kind == PadBind::AxisPlus);
    return {};
}

std::string PadBindName(const PadBind& b, const std::string& device) {
    const HostPadState* pad = nullptr;
    for (const HostPadState& p : g_pads) if (!device.empty() && p.guid == device) { pad = &p; break; }
    if (!pad) return PadBindName(b);
    const SDL_GamepadType type = SDL_GetGamepadType(pad->pad);
    const bool ps = type == SDL_GAMEPAD_TYPE_PS3 || type == SDL_GAMEPAD_TYPE_PS4 || type == SDL_GAMEPAD_TYPE_PS5;
    const bool xbox = type == SDL_GAMEPAD_TYPE_XBOX360 || type == SDL_GAMEPAD_TYPE_XBOXONE || type == SDL_GAMEPAD_TYPE_STANDARD;
    if (b.kind == PadBind::Button) {
        switch (SDL_GetGamepadButtonLabel(pad->pad, SDL_GamepadButton(b.index))) {
            case SDL_GAMEPAD_BUTTON_LABEL_A: return "A";
            case SDL_GAMEPAD_BUTTON_LABEL_B: return "B";
            case SDL_GAMEPAD_BUTTON_LABEL_X: return "X";
            case SDL_GAMEPAD_BUTTON_LABEL_Y: return "Y";
            case SDL_GAMEPAD_BUTTON_LABEL_CROSS: return "Cross";
            case SDL_GAMEPAD_BUTTON_LABEL_CIRCLE: return "Circle";
            case SDL_GAMEPAD_BUTTON_LABEL_SQUARE: return "Square";
            case SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE: return "Triangle";
            default: break;
        }
        if (b.index == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER) return ps ? "L1" : xbox ? "LB" : "L";
        if (b.index == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) return ps ? "R1" : xbox ? "RB" : "R";
        if (b.index == SDL_GAMEPAD_BUTTON_LEFT_STICK && ps) return "L3";
        if (b.index == SDL_GAMEPAD_BUTTON_RIGHT_STICK && ps) return "R3";
        if (b.index == SDL_GAMEPAD_BUTTON_BACK) return ps ? "Share" : xbox ? "View" : "−";
        if (b.index == SDL_GAMEPAD_BUTTON_START) return ps ? "Options" : xbox ? "Menu" : "+";
        if (b.index == SDL_GAMEPAD_BUTTON_GUIDE) return ps ? "PS" : xbox ? "Xbox" : "Home";
    } else if (b.kind == PadBind::AxisPlus) {
        if (b.index == SDL_GAMEPAD_AXIS_LEFT_TRIGGER) return ps ? "L2" : xbox ? "LT" : "ZL";
        if (b.index == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) return ps ? "R2" : xbox ? "RT" : "ZR";
    }
    return PadBindName(b);
}

// ---- The emulated controllers

void Controls::SetConfig(const InputConfig& cfg) {
    if (cfg_.pro.classic != cfg.pro.classic) {
        auto& old = remote::TheHands(cfg_.pro.classic ? remote::Kind::Remote : remote::Kind::Pro);
        old.pro.fetch_and(~proButtons_);
        if (proSticks_) old.lx = old.ly = old.rx = old.ry = 0;
        proButtons_ = 0;
        proSticks_ = false;
    }
    cfg_ = cfg;
    remote::TheHands().extension = cfg.pro.classic == 2 ? remote::Extension::ClassicPro :
                                   cfg.pro.classic == 1 ? remote::Extension::Classic :
                                   cfg.remote.nunchuk ? remote::Extension::Nunchuk : remote::Extension::None;
}

bool Controls::HostMotion(float acc[3], float rate[3]) const {
    if (!padMotion_) return false;
    for (int i = 0; i < 3; i++) { acc[i] = motionAcc_[i]; rate[i] = motionRate_[i]; }
    return true;
}

void Controls::Update(const bool* ks, const PointerState& ptr) {
    RefreshPads();

    // Who drives what (see controls.h).
    const EmulatedController all[3] = { EmulatedController::GamePad, EmulatedController::ProController, EmulatedController::WiiRemote };
    Source src[3];
    bool driven[3];
    for (int c = 0; c < 3; c++) {
        const ControllerConfig& cfg = cfg_.For(all[c]);
        src[c].cfg = &cfg;
        src[c].keys = all[c] == cfg_.active ? ks : nullptr;
        driven[c] = all[c] == cfg_.active || !cfg.device.empty();
    }
    if (padsOn_) {
        for (HostPadState& p : g_pads) {
            for (int c = 0; c < 3; c++) {
                if (!driven[c]) continue;
                const std::string& want = src[c].cfg->device;
                bool mine = want == p.guid;
                if (want.empty()) {   // any controller that no other driven one has named
                    mine = true;
                    for (int o = 0; o < 3; o++) if (o != c && driven[o] && src[o].cfg->device == p.guid) mine = false;
                }
                if (mine) src[c].pads.push_back(&p);
            }
        }
    }

    // ---- 1. Wii U GamePad
    gamepad::Input in{};
    const Source& g = src[0];
    if (driven[0]) {
        uint32_t b = 0;
        static const struct { int idx; uint32_t bit; } map[] = {
            {pad_ctrl::A, GAMEPAD_BUTTON_A}, {pad_ctrl::B, GAMEPAD_BUTTON_B},
            {pad_ctrl::X, GAMEPAD_BUTTON_X}, {pad_ctrl::Y, GAMEPAD_BUTTON_Y},
            {pad_ctrl::L, GAMEPAD_BUTTON_L}, {pad_ctrl::R, GAMEPAD_BUTTON_R},
            {pad_ctrl::ZL, GAMEPAD_BUTTON_ZL}, {pad_ctrl::ZR, GAMEPAD_BUTTON_ZR},
            {pad_ctrl::Plus, GAMEPAD_BUTTON_PLUS}, {pad_ctrl::Minus, GAMEPAD_BUTTON_MINUS},
            {pad_ctrl::Home, GAMEPAD_BUTTON_HOME},
            {pad_ctrl::DpadUp, GAMEPAD_BUTTON_UP}, {pad_ctrl::DpadDown, GAMEPAD_BUTTON_DOWN},
            {pad_ctrl::DpadLeft, GAMEPAD_BUTTON_LEFT}, {pad_ctrl::DpadRight, GAMEPAD_BUTTON_RIGHT},
        };
        for (const auto& m : map) if (g.Pressed(m.idx)) b |= m.bit;
        in.buttons = uint16_t(b);
        // gamepad::Input's sticks are -1..1, the full 12-bit range of the button controller's report (gamepad.cpp,
        // Stick); keys give the ends, a host stick the places between in proportion (an ASSUMPTION that the
        // console's calibration is linear over that range: PHILOSOPHY.md rule 6).
        g.Stick(pad_ctrl::LStickUp, pad_ctrl::LStickDown, pad_ctrl::LStickLeft, pad_ctrl::LStickRight, in.lx, in.ly);
        g.Stick(pad_ctrl::RStickUp, pad_ctrl::RStickDown, pad_ctrl::RStickLeft, pad_ctrl::RStickRight, in.rx, in.ry);
        in.l3 = g.Pressed(pad_ctrl::LStickClick);
        in.r3 = g.Pressed(pad_ctrl::RStickClick);
        in.power = g.Pressed(pad_ctrl::Power);

        const bool tvNow = g.Pressed(pad_ctrl::Tv);
        const bool syncNow = g.Pressed(pad_ctrl::Sync);
        const bool vdNow = g.Pressed(pad_ctrl::VolDown);
        const bool vuNow = g.Pressed(pad_ctrl::VolUp);
        if (tvNow && !prevPadTv_) padTv_ = true;
        if (syncNow && !prevPadSync_) padSync_ = true;
        if (vdNow && !prevVolDown_) volumeSteps_--;
        if (vuNow && !prevVolUp_) volumeSteps_++;
        prevPadTv_ = tvNow; prevPadSync_ = syncNow; prevVolDown_ = vdNow; prevVolUp_ = vuNow;
    } else {
        prevPadSync_ = prevPadTv_ = prevVolDown_ = prevVolUp_ = false;
    }
    pad_ = in;
    // Its motion sensors, from a host controller's held the same way (SDL's axes for a controller in the hands
    // are the GamePad's: right, out of its face, towards the person; both right-handed).
    {
        float a[3], r[3] = { 0, 0, 0 };
        if (driven[0] && g.Sensor(SDL_SENSOR_ACCEL, a)) {
            g.Sensor(SDL_SENSOR_GYRO, r);
            for (int i = 0; i < 3; i++) { motionAcc_[i] = a[i] / kStandardGravity; motionRate_[i] = r[i]; }
            gamepad::MotionSensed(motionAcc_, motionRate_);
            padMotion_ = true;
        } else if (padMotion_) {
            gamepad::MotionAtRest();
            padMotion_ = false;
        }
    }

    // ---- 2. Wii U Pro Controller
    {
        const Source& s = src[1];
        uint32_t pb = 0;
        int stick[4] = {0, 0, 0, 0};
        if (driven[1]) {
            static const struct { int idx; uint32_t bit; } map[] = {
                {pro_ctrl::A, remote::kProA}, {pro_ctrl::B, remote::kProB},
                {pro_ctrl::X, remote::kProX}, {pro_ctrl::Y, remote::kProY},
                {pro_ctrl::L, remote::kProL}, {pro_ctrl::R, remote::kProR},
                {pro_ctrl::ZL, remote::kProZL}, {pro_ctrl::ZR, remote::kProZR},
                {pro_ctrl::Plus, remote::kProPlus}, {pro_ctrl::Minus, remote::kProMinus},
                {pro_ctrl::Home, remote::kProHome},
                {pro_ctrl::DpadUp, remote::kProUp}, {pro_ctrl::DpadDown, remote::kProDown},
                {pro_ctrl::DpadLeft, remote::kProLeft}, {pro_ctrl::DpadRight, remote::kProRight},
                {pro_ctrl::LStickClick, remote::kProL3}, {pro_ctrl::RStickClick, remote::kProR3},
            };
            for (const auto& m : map) if (s.Pressed(m.idx)) pb |= m.bit;
            float x, y;
            s.Stick(pro_ctrl::LStickUp, pro_ctrl::LStickDown, pro_ctrl::LStickLeft, pro_ctrl::LStickRight, x, y);
            stick[0] = Thousandths(x); stick[1] = Thousandths(y);
            s.Stick(pro_ctrl::RStickUp, pro_ctrl::RStickDown, pro_ctrl::RStickLeft, pro_ctrl::RStickRight, x, y);
            stick[2] = Thousandths(x); stick[3] = Thousandths(y);
        }
        remote::Hands& pro = remote::TheHands(cfg_.pro.classic ? remote::Kind::Remote : remote::Kind::Pro);
        if (pb != proButtons_) { pro.pro.store((pro.pro.load() & ~proButtons_) | pb); proButtons_ = pb; }
        const bool away = stick[0] || stick[1] || stick[2] || stick[3];
        if (away || proSticks_) { pro.lx.store(stick[0]); pro.ly.store(stick[1]); pro.rx.store(stick[2]); pro.ry.store(stick[3]); }
        proSticks_ = away;
    }

    // ---- 3. Wii Remote, Nunchuk, pointer and shake
    {
        const Source& s = src[2];
        const auto& cfg = cfg_.remote;
        const bool active = cfg_.active == EmulatedController::WiiRemote;
        remote::Hands& hands = remote::TheHands();
        uint32_t rb = 0;
        int nx = 0, ny = 0;
        bool shaking = false;
        if (driven[2]) {
            static const struct { int idx; uint32_t bit; } map[] = {
                {remote_ctrl::A, remote::kA}, {remote_ctrl::B, remote::kB},
                {remote_ctrl::One, remote::kOne}, {remote_ctrl::Two, remote::kTwo},
                {remote_ctrl::Plus, remote::kPlus}, {remote_ctrl::Minus, remote::kMinus},
                {remote_ctrl::Home, remote::kHome},
                {remote_ctrl::DpadUp, remote::kUp}, {remote_ctrl::DpadDown, remote::kDown},
                {remote_ctrl::DpadLeft, remote::kLeft}, {remote_ctrl::DpadRight, remote::kRight},
                {remote_ctrl::NunchukC, remote::kC}, {remote_ctrl::NunchukZ, remote::kZ},
            };
            for (const auto& m : map) if (s.Pressed(m.idx)) rb |= m.bit;
            float x, y;
            s.Stick(remote_ctrl::NunchukUp, remote_ctrl::NunchukDown, remote_ctrl::NunchukLeft, remote_ctrl::NunchukRight, x, y);
            nx = Thousandths(x); ny = Thousandths(y);
            shaking = s.Pressed(remote_ctrl::Shake);
        }
        float a[3];
        if (shaking) {
            shakePhase_ = (shakePhase_ + 1) & 7;
            hands.ax.store((shakePhase_ < 4 ? 1 : -1) * 2200);
            hands.ay.store(0);
            hands.az.store(1000);
            remoteTilted_ = true;
        } else if (driven[2] && s.Sensor(SDL_SENSOR_ACCEL, a)) {
            // A host controller's accelerometer as the remote's (its axes: X towards its left side, Y towards its
            // back end, Z out of its face). Held as the bindings have it: sideways, its pointer end to the left
            // (the remote's left side towards the person, its back end to the right); with a Nunchuk, upright,
            // pointing away from the person.
            const float sx = a[0] / kStandardGravity, sy = a[1] / kStandardGravity, sz = a[2] / kStandardGravity;
            if (cfg.nunchuk) { hands.ax.store(Thousandths(-sx)); hands.ay.store(Thousandths(sz)); }
            else { hands.ax.store(Thousandths(sz)); hands.ay.store(Thousandths(sx)); }
            hands.az.store(Thousandths(sy));
            remoteMotion_ = true;
        } else if (remoteTilted_ || remoteMotion_) {
            hands.ax.store(0); hands.ay.store(0); hands.az.store(1000);
            remoteTilted_ = remoteMotion_ = false;
        }
        if (!shaking) remoteTilted_ = false;
        if (active && cfg.mousePointer) {
            // Pointed at the GamePad's screen, the remote sees the GamePad's lights only while they are on.
            const bool overPad = !ptr.overTv && ptr.overPad && hands.gamePadLights.load(std::memory_order_relaxed);
            const bool over = ptr.overTv || overPad;
            hands.atGamePad.store(overPad);
            hands.pointX.store(over ? ptr.x : -1);
            hands.pointY.store(over ? ptr.y : -1);
            if (over) {
                if (ptr.left) rb |= remote::kA;
                if (ptr.right) rb |= remote::kB;
            }
        } else {
            hands.pointX.store(-1);
            hands.pointY.store(-1);
        }
        if (rb != remoteButtons_) { hands.buttons.store((hands.buttons.load() & ~remoteButtons_) | rb); remoteButtons_ = rb; }
        const bool stickAway = nx != 0 || ny != 0;
        if (stickAway || remoteStick_) { hands.nx.store(nx); hands.ny.store(ny); }
        remoteStick_ = stickAway;
    }

    // ---- Rumble, back to the host controllers that drive each emulated one. (Strengths are our choice: the
    // GamePad's and the Pro Controller's motors felt in both of the host's, the Wii Remote's small one mostly in
    // the light one.)
    const bool rumble[3] = { gamepad::Rumbling(), remote::TheFeedback(cfg_.pro.classic ? remote::Kind::Remote : remote::Kind::Pro).rumble.load(),
                             remote::TheFeedback(remote::Kind::Remote).rumble.load() };
    static const Uint16 strength[3][2] = { { 0xA000, 0x6000 }, { 0x8000, 0x8000 }, { 0x3000, 0xC000 } };
    for (HostPadState& p : g_pads) {
        int by = -1;
        for (int c = 0; c < 3 && by < 0; c++)
            if (rumble[c] && std::find(src[c].pads.begin(), src[c].pads.end(), &p) != src[c].pads.end()) by = c;
        Rumble(p, by >= 0, by >= 0 ? strength[by][0] : 0, by >= 0 ? strength[by][1] : 0);
    }
}

} // namespace app
