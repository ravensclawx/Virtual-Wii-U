#import <Foundation/Foundation.h>
#include "app/input.h"
#include <SDL2/SDL.h>
#include <algorithm>
#include <cstdio>

namespace app {

namespace {

const char* const kPadLabels[pad_ctrl::Count] = {
    "A", "B", "X", "Y",
    "L", "R", "ZL", "ZR",
    "+", "−", "Home",
    "Up", "Down", "Left", "Right",
    "Up", "Down", "Left", "Right", "Click",
    "Up", "Down", "Left", "Right", "Click",
    "Power", "TV", "Sync", "Volume −", "Volume +"
};

const char* const kProLabels[pro_ctrl::Count] = {
    "A", "B", "X", "Y",
    "L", "R", "ZL", "ZR",
    "+", "−", "Home",
    "Up", "Down", "Left", "Right",
    "Up", "Down", "Left", "Right", "Click",
    "Up", "Down", "Left", "Right", "Click"
};

const char* const kRemoteLabels[remote_ctrl::Count] = {
    "A", "B", "1", "2",
    "+", "−", "Home",
    "Up", "Down", "Left", "Right",
    "C", "Z",
    "Up", "Down", "Left", "Right",
    "Shake"
};

NSString* TypeKey(EmulatedController c) {
    switch (c) {
        case EmulatedController::GamePad: return @"GamePad";
        case EmulatedController::ProController: return @"ProController";
        case EmulatedController::WiiRemote: return @"WiiRemote";
    }
    return @"GamePad";
}

NSDictionary* SerializeController(const ControllerConfig& cfg) {
    NSMutableArray* slots = [NSMutableArray arrayWithCapacity:size_t(ControlCount(cfg.type))];
    const int n = ControlCount(cfg.type);
    for (int i = 0; i < n; i++) {
        [slots addObject:@(cfg.keys[size_t(i)])];
    }
    return @{
        @"nunchuk": @(cfg.nunchuk),
        @"pointer": @(cfg.mousePointer),
        @"slots": slots
    };
}

ControllerConfig DeserializeController(EmulatedController type, NSDictionary* d) {
    ControllerConfig cfg = ControllerConfig::Defaults(type);
    if (![d isKindOfClass:NSDictionary.class]) return cfg;
    if (NSNumber* v = d[@"nunchuk"]; [v isKindOfClass:NSNumber.class]) cfg.nunchuk = v.boolValue;
    if (NSNumber* v = d[@"pointer"]; [v isKindOfClass:NSNumber.class]) cfg.mousePointer = v.boolValue;
    if (NSArray* slots = d[@"slots"]; [slots isKindOfClass:NSArray.class]) {
        const int n = std::min(ControlCount(type), int(slots.count));
        for (int i = 0; i < n; i++) {
            id entry = slots[size_t(i)];
            // Older profiles stored keyboard and physical bindings together.
            if ([entry isKindOfClass:NSDictionary.class]) {
                NSNumber* kind = entry[@"kk"];
                if (![kind isKindOfClass:NSNumber.class]) continue;
                entry = kind.intValue == 1 ? entry[@"kc"] : @0;
            }
            if (![entry isKindOfClass:NSNumber.class]) continue;
            const int code = [entry intValue];
            cfg.keys[size_t(i)] = code >= 0 && code < SDL_NUM_SCANCODES ? code : 0;
        }
    }
    return cfg;
}

} // namespace

int ControlCount(EmulatedController c) {
    switch (c) {
        case EmulatedController::GamePad: return pad_ctrl::Count;
        case EmulatedController::ProController: return pro_ctrl::Count;
        case EmulatedController::WiiRemote: return remote_ctrl::Count;
    }
    return 0;
}

const char* ControlLabel(EmulatedController c, int index) {
    if (index < 0 || index >= ControlCount(c)) return "";
    switch (c) {
        case EmulatedController::GamePad: return kPadLabels[index];
        case EmulatedController::ProController: return kProLabels[index];
        case EmulatedController::WiiRemote: return kRemoteLabels[index];
    }
    return "";
}

ControllerConfig ControllerConfig::Defaults(EmulatedController type) {
    ControllerConfig c;
    c.type = type;
    if (type == EmulatedController::WiiRemote) {
        c.keys[remote_ctrl::A] = SDL_SCANCODE_Z;
        c.keys[remote_ctrl::B] = SDL_SCANCODE_X;
        c.keys[remote_ctrl::One] = SDL_SCANCODE_1;
        c.keys[remote_ctrl::Two] = SDL_SCANCODE_2;
        c.keys[remote_ctrl::Plus] = SDL_SCANCODE_EQUALS;
        c.keys[remote_ctrl::Minus] = SDL_SCANCODE_MINUS;
        c.keys[remote_ctrl::Home] = SDL_SCANCODE_H;
        c.keys[remote_ctrl::DpadUp] = SDL_SCANCODE_UP;
        c.keys[remote_ctrl::DpadDown] = SDL_SCANCODE_DOWN;
        c.keys[remote_ctrl::DpadLeft] = SDL_SCANCODE_LEFT;
        c.keys[remote_ctrl::DpadRight] = SDL_SCANCODE_RIGHT;
        c.keys[remote_ctrl::NunchukC] = SDL_SCANCODE_C;
        c.keys[remote_ctrl::NunchukZ] = SDL_SCANCODE_V;
        c.keys[remote_ctrl::NunchukUp] = SDL_SCANCODE_W;
        c.keys[remote_ctrl::NunchukDown] = SDL_SCANCODE_S;
        c.keys[remote_ctrl::NunchukLeft] = SDL_SCANCODE_A;
        c.keys[remote_ctrl::NunchukRight] = SDL_SCANCODE_D;
        c.keys[remote_ctrl::Shake] = SDL_SCANCODE_R;
    } else {
        // The Pro Controller has the same button order through the stick clicks.
        static_assert(int(pro_ctrl::Count) == int(pad_ctrl::Power));
        c.keys[pad_ctrl::A] = SDL_SCANCODE_L;
        c.keys[pad_ctrl::B] = SDL_SCANCODE_K;
        c.keys[pad_ctrl::X] = SDL_SCANCODE_I;
        c.keys[pad_ctrl::Y] = SDL_SCANCODE_J;
        c.keys[pad_ctrl::L] = SDL_SCANCODE_Q;
        c.keys[pad_ctrl::R] = SDL_SCANCODE_E;
        c.keys[pad_ctrl::ZL] = SDL_SCANCODE_Z;
        c.keys[pad_ctrl::ZR] = SDL_SCANCODE_X;
        c.keys[pad_ctrl::Plus] = SDL_SCANCODE_RETURN;
        c.keys[pad_ctrl::Minus] = SDL_SCANCODE_BACKSPACE;
        c.keys[pad_ctrl::Home] = SDL_SCANCODE_H;
        c.keys[pad_ctrl::DpadUp] = SDL_SCANCODE_UP;
        c.keys[pad_ctrl::DpadDown] = SDL_SCANCODE_DOWN;
        c.keys[pad_ctrl::DpadLeft] = SDL_SCANCODE_LEFT;
        c.keys[pad_ctrl::DpadRight] = SDL_SCANCODE_RIGHT;
        c.keys[pad_ctrl::LStickUp] = SDL_SCANCODE_W;
        c.keys[pad_ctrl::LStickDown] = SDL_SCANCODE_S;
        c.keys[pad_ctrl::LStickLeft] = SDL_SCANCODE_A;
        c.keys[pad_ctrl::LStickRight] = SDL_SCANCODE_D;
        c.keys[pad_ctrl::LStickClick] = SDL_SCANCODE_F;
        c.keys[pad_ctrl::RStickUp] = SDL_SCANCODE_U;
        c.keys[pad_ctrl::RStickDown] = SDL_SCANCODE_N;
        c.keys[pad_ctrl::RStickLeft] = SDL_SCANCODE_B;
        c.keys[pad_ctrl::RStickRight] = SDL_SCANCODE_M;
        c.keys[pad_ctrl::RStickClick] = SDL_SCANCODE_G;
        if (type == EmulatedController::GamePad) {
            c.keys[pad_ctrl::Power] = SDL_SCANCODE_P;
            c.keys[pad_ctrl::Tv] = SDL_SCANCODE_T;
            c.keys[pad_ctrl::Sync] = SDL_SCANCODE_Y;
            c.keys[pad_ctrl::VolDown] = SDL_SCANCODE_LEFTBRACKET;
            c.keys[pad_ctrl::VolUp] = SDL_SCANCODE_RIGHTBRACKET;
        }
    }
    return c;
}

InputConfig InputConfig::Load() {
    InputConfig cfg;
    @autoreleasepool {
        NSDictionary* root = [NSUserDefaults.standardUserDefaults dictionaryForKey:@"InputConfig"];
        if (![root isKindOfClass:NSDictionary.class]) return cfg;
        NSNumber* active = root[@"active"];
        if ([active isKindOfClass:NSNumber.class] && active.intValue >= 0 && active.intValue <= 2)
            cfg.active = EmulatedController(active.intValue);
        cfg.gamepad = DeserializeController(EmulatedController::GamePad, root[@"GamePad"]);
        cfg.pro = DeserializeController(EmulatedController::ProController, root[@"ProController"]);
        cfg.remote = DeserializeController(EmulatedController::WiiRemote, root[@"WiiRemote"]);
    }
    return cfg;
}

void InputConfig::Save() const {
    @autoreleasepool {
        NSDictionary* root = @{
            @"active": @(int(active)),
            @"GamePad": SerializeController(gamepad),
            @"ProController": SerializeController(pro),
            @"WiiRemote": SerializeController(remote)
        };
        [NSUserDefaults.standardUserDefaults setObject:root forKey:@"InputConfig"];
    }
}

std::string KeyName(int code) {
    if (!code) return "—";
    switch (code) {
        case SDL_SCANCODE_RETURN: return "↩";
        case SDL_SCANCODE_BACKSPACE: return "⌫";
        case SDL_SCANCODE_UP: return "↑";
        case SDL_SCANCODE_DOWN: return "↓";
        case SDL_SCANCODE_LEFT: return "←";
        case SDL_SCANCODE_RIGHT: return "→";
    }
    const char* name = SDL_GetScancodeName(SDL_Scancode(code));
    if (name && name[0]) return name;
    return "Key " + std::to_string(code);
}

int MacKeyCodeToScancode(uint16_t keyCode) {
    // macOS virtual key codes (Carbon Events.h kVK_*) -> SDL_Scancode.
    static constexpr SDL_Scancode kMap[128] = {
        /* 0x00 */ SDL_SCANCODE_A, SDL_SCANCODE_S, SDL_SCANCODE_D, SDL_SCANCODE_F,
        /* 0x04 */ SDL_SCANCODE_H, SDL_SCANCODE_G, SDL_SCANCODE_Z, SDL_SCANCODE_X,
        /* 0x08 */ SDL_SCANCODE_C, SDL_SCANCODE_V, SDL_SCANCODE_NONUSBACKSLASH, SDL_SCANCODE_B,
        /* 0x0C */ SDL_SCANCODE_Q, SDL_SCANCODE_W, SDL_SCANCODE_E, SDL_SCANCODE_R,
        /* 0x10 */ SDL_SCANCODE_Y, SDL_SCANCODE_T, SDL_SCANCODE_1, SDL_SCANCODE_2,
        /* 0x14 */ SDL_SCANCODE_3, SDL_SCANCODE_4, SDL_SCANCODE_6, SDL_SCANCODE_5,
        /* 0x18 */ SDL_SCANCODE_EQUALS, SDL_SCANCODE_9, SDL_SCANCODE_7, SDL_SCANCODE_MINUS,
        /* 0x1C */ SDL_SCANCODE_8, SDL_SCANCODE_0, SDL_SCANCODE_RIGHTBRACKET, SDL_SCANCODE_O,
        /* 0x20 */ SDL_SCANCODE_U, SDL_SCANCODE_LEFTBRACKET, SDL_SCANCODE_I, SDL_SCANCODE_P,
        /* 0x24 */ SDL_SCANCODE_RETURN, SDL_SCANCODE_L, SDL_SCANCODE_J, SDL_SCANCODE_APOSTROPHE,
        /* 0x28 */ SDL_SCANCODE_K, SDL_SCANCODE_SEMICOLON, SDL_SCANCODE_BACKSLASH, SDL_SCANCODE_COMMA,
        /* 0x2C */ SDL_SCANCODE_SLASH, SDL_SCANCODE_N, SDL_SCANCODE_M, SDL_SCANCODE_PERIOD,
        /* 0x30 */ SDL_SCANCODE_TAB, SDL_SCANCODE_SPACE, SDL_SCANCODE_GRAVE, SDL_SCANCODE_BACKSPACE,
        /* 0x34 */ SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_ESCAPE, SDL_SCANCODE_RGUI, SDL_SCANCODE_LGUI,
        /* 0x38 */ SDL_SCANCODE_LSHIFT, SDL_SCANCODE_CAPSLOCK, SDL_SCANCODE_LALT, SDL_SCANCODE_LCTRL,
        /* 0x3C */ SDL_SCANCODE_RSHIFT, SDL_SCANCODE_RALT, SDL_SCANCODE_RCTRL, SDL_SCANCODE_UNKNOWN,
        /* 0x40 */ SDL_SCANCODE_F17, SDL_SCANCODE_KP_PERIOD, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_KP_MULTIPLY,
        /* 0x44 */ SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_KP_PLUS, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_NUMLOCKCLEAR,
        /* 0x48 */ SDL_SCANCODE_VOLUMEUP, SDL_SCANCODE_VOLUMEDOWN, SDL_SCANCODE_MUTE, SDL_SCANCODE_KP_DIVIDE,
        /* 0x4C */ SDL_SCANCODE_KP_ENTER, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_KP_MINUS, SDL_SCANCODE_F18,
        /* 0x50 */ SDL_SCANCODE_F19, SDL_SCANCODE_KP_EQUALS, SDL_SCANCODE_KP_0, SDL_SCANCODE_KP_1,
        /* 0x54 */ SDL_SCANCODE_KP_2, SDL_SCANCODE_KP_3, SDL_SCANCODE_KP_4, SDL_SCANCODE_KP_5,
        /* 0x58 */ SDL_SCANCODE_KP_6, SDL_SCANCODE_KP_7, SDL_SCANCODE_F20, SDL_SCANCODE_KP_8,
        /* 0x5C */ SDL_SCANCODE_KP_9, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_UNKNOWN,
        /* 0x60 */ SDL_SCANCODE_F5, SDL_SCANCODE_F6, SDL_SCANCODE_F7, SDL_SCANCODE_F3,
        /* 0x64 */ SDL_SCANCODE_F8, SDL_SCANCODE_F9, SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_F11,
        /* 0x68 */ SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_PRINTSCREEN, SDL_SCANCODE_F16, SDL_SCANCODE_SCROLLLOCK,
        /* 0x6C */ SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_F10, SDL_SCANCODE_APPLICATION, SDL_SCANCODE_F12,
        /* 0x70 */ SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_PAUSE, SDL_SCANCODE_INSERT, SDL_SCANCODE_HOME,
        /* 0x74 */ SDL_SCANCODE_PAGEUP, SDL_SCANCODE_DELETE, SDL_SCANCODE_F4, SDL_SCANCODE_END,
        /* 0x78 */ SDL_SCANCODE_F2, SDL_SCANCODE_PAGEDOWN, SDL_SCANCODE_F1, SDL_SCANCODE_LEFT,
        /* 0x7C */ SDL_SCANCODE_RIGHT, SDL_SCANCODE_DOWN, SDL_SCANCODE_UP, SDL_SCANCODE_UNKNOWN,
    };
    return keyCode < 128 ? int(kMap[keyCode]) : 0;
}

std::vector<std::string> ListInputProfiles(EmulatedController type) {
    std::vector<std::string> names;
    @autoreleasepool {
        NSDictionary* all = [NSUserDefaults.standardUserDefaults dictionaryForKey:@"InputProfiles"];
        NSDictionary* bucket = [all isKindOfClass:NSDictionary.class] ? all[TypeKey(type)] : nil;
        if ([bucket isKindOfClass:NSDictionary.class]) {
            for (NSString* k in bucket.allKeys)
                if ([k isKindOfClass:NSString.class]) names.push_back(k.UTF8String);
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

bool SaveInputProfile(const std::string& name, const ControllerConfig& cfg) {
    if (name.empty()) return false;
    @autoreleasepool {
        NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
        NSMutableDictionary* all = [[d dictionaryForKey:@"InputProfiles"] mutableCopy] ?: [NSMutableDictionary new];
        NSString* tk = TypeKey(cfg.type);
        NSMutableDictionary* bucket = [all[tk] isKindOfClass:NSDictionary.class] ? [all[tk] mutableCopy] : [NSMutableDictionary new];
        bucket[@(name.c_str())] = SerializeController(cfg);
        all[tk] = bucket;
        [d setObject:all forKey:@"InputProfiles"];
    }
    return true;
}

bool LoadInputProfile(const std::string& name, EmulatedController type, ControllerConfig& out) {
    if (name.empty()) return false;
    @autoreleasepool {
        NSDictionary* all = [NSUserDefaults.standardUserDefaults dictionaryForKey:@"InputProfiles"];
        NSDictionary* bucket = [all isKindOfClass:NSDictionary.class] ? all[TypeKey(type)] : nil;
        NSDictionary* data = [bucket isKindOfClass:NSDictionary.class] ? bucket[@(name.c_str())] : nil;
        if (![data isKindOfClass:NSDictionary.class]) return false;
        out = DeserializeController(type, data);
        return true;
    }
}

bool DeleteInputProfile(const std::string& name, EmulatedController type) {
    if (name.empty()) return false;
    @autoreleasepool {
        NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
        NSMutableDictionary* all = [[d dictionaryForKey:@"InputProfiles"] mutableCopy];
        if (![all isKindOfClass:NSMutableDictionary.class]) return false;
        NSString* tk = TypeKey(type);
        NSMutableDictionary* bucket = [all[tk] isKindOfClass:NSDictionary.class] ? [all[tk] mutableCopy] : nil;
        if (!bucket || !bucket[@(name.c_str())]) return false;
        [bucket removeObjectForKey:@(name.c_str())];
        all[tk] = bucket;
        [d setObject:all forKey:@"InputProfiles"];
        return true;
    }
}

} // namespace app
