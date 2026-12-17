#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include "app/ui.h"
#include <cmath>
#include "app/gui/design.h"
#include "app/audio.h"
#include "app/frontend.h"
#include "app/window.h"
#include "app/gui/settings_window.h"
#include "app/gui/input_window.h"
#include "app/gui/downloader_window.h"
#include "app/gui/gamepad_access.h"
#include "app/gui/real_gamepad.h"
#include "console/disc_drive.h"
#include "console/media_slots.h"
#include "console/smc.h"
#include "console/usb_keyboard.h"
#include "gamepad/gamepad.h"

using namespace app;

namespace {

using app::gui::GamePadGlyph;

Ui* g_ui = nullptr;
NSString* Str(const std::string& s) { return [NSString stringWithUTF8String:s.c_str()] ?: @""; }

} // namespace

@interface VirtualWiiULedView : NSView
- (void)setColour:(console::Lamps::Colour)colour pulsing:(BOOL)pulsing;
@end

@implementation VirtualWiiULedView {
    CALayer* _dot;
    console::Lamps::Colour _colour;
    BOOL _pulsing;
    BOOL _initialized;
}

- (instancetype)initWithFrame:(NSRect)frame {
    if ((self = [super initWithFrame:frame])) {
        self.wantsLayer = YES;
        self.layer.masksToBounds = NO;
        _dot = [CALayer layer];
        _dot.bounds = CGRectMake(0, 0, 8, 8);
        _dot.position = CGPointMake(frame.size.width * 0.5, frame.size.height * 0.5);
        _dot.cornerRadius = 4.0;
        _dot.borderWidth = 0.5;
        _dot.shadowOffset = CGSizeZero;
        _dot.shadowRadius = 3.5;
        [self.layer addSublayer:_dot];
        _colour = console::Lamps::Colour::Unset;
        _pulsing = NO;
        self.accessibilityElement = YES;
        self.accessibilityRole = NSAccessibilityStaticTextRole;
        self.accessibilityLabel = @"Console Power LED";
        [self refreshLayer];
    }
    return self;
}

- (NSSize)intrinsicContentSize { return NSMakeSize(14, 22); }

- (void)layout {
    [super layout];
    _dot.position = CGPointMake(self.bounds.size.width * 0.5, self.bounds.size.height * 0.5);
}

- (void)viewDidChangeEffectiveAppearance {
    [super viewDidChangeEffectiveAppearance];
    [self refreshLayer];
}

- (void)setColour:(console::Lamps::Colour)colour pulsing:(BOOL)pulsing {
    if (_initialized && _colour == colour && _pulsing == pulsing) return;
    _initialized = YES;
    _colour = colour;
    _pulsing = pulsing;
    [self refreshLayer];
}

- (void)refreshLayer {
    using C = console::Lamps::Colour;
    NSColor* fill = nil;
    NSString* desc = @"Power: Off";
    BOOL lit = YES;
    switch (_colour) {
        case C::Blue:
            fill = [NSColor colorWithSRGBRed:0.10 green:0.62 blue:1.00 alpha:1.0];
            desc = _pulsing ? @"Power: On (Pulsing)" : @"Power: On";
            break;
        case C::Orange:
            fill = [NSColor colorWithSRGBRed:1.00 green:0.58 blue:0.00 alpha:1.0];
            desc = _pulsing ? @"Power: Standby (Active)" : @"Power: Standby";
            break;
        case C::Red:
            fill = [NSColor colorWithSRGBRed:0.95 green:0.22 blue:0.20 alpha:1.0];
            desc = _pulsing ? @"Power: Standby (Pulsing)" : @"Power: Standby";
            break;
        case C::Off:
        case C::Unset:
            lit = NO;
            desc = @"Power: Off";
            break;
    }
    self.toolTip = desc;
    self.accessibilityValue = desc;

    [self.effectiveAppearance performAsCurrentDrawingAppearance:^{
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        if (lit) {
            _dot.backgroundColor = fill.CGColor;
            _dot.borderColor = [[NSColor blackColor] colorWithAlphaComponent:0.18].CGColor;
            _dot.shadowColor = fill.CGColor;
            _dot.shadowOpacity = 0.65f;
        } else {
            _dot.backgroundColor = [[NSColor labelColor] colorWithAlphaComponent:0.18].CGColor;
            _dot.borderColor = [[NSColor labelColor] colorWithAlphaComponent:0.14].CGColor;
            _dot.shadowColor = nil;
            _dot.shadowOpacity = 0.0f;
        }
        [CATransaction commit];
    }];

    if (lit && _pulsing) {
        if (![_dot animationForKey:@"pulse"]) {
            CABasicAnimation* anim = [CABasicAnimation animationWithKeyPath:@"opacity"];
            anim.fromValue = @1.0;
            anim.toValue = @0.25;
            anim.duration = 0.75;
            anim.autoreverses = YES;
            anim.repeatCount = HUGE_VALF;
            anim.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut];
            [_dot addAnimation:anim forKey:@"pulse"];
        }
    } else {
        [_dot removeAnimationForKey:@"pulse"];
        _dot.opacity = 1.0f;
    }
}

@end

@interface VirtualWiiUMenuController : NSObject <NSMenuItemValidation, NSToolbarDelegate>
@property(strong) NSWindow* aboutWindow;
@property(strong) VirtualWiiULedView* powerLed;
@property(weak) NSToolbarItem* powerItem;
@property(strong) NSSegmentedControl* screens;
@property(weak) NSToolbarItem* screensItem;
@property(weak) NSToolbarItem* realPad;
- (void)updateRealPad;
@end

@implementation VirtualWiiUMenuController

- (void)about:(id)sender {
    if (!self.aboutWindow) {
        const CGFloat width = 340;
        auto window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, width, 270)
            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
            backing:NSBackingStoreBuffered defer:NO];
        window.title = @"About Virtual Wii U";
        window.titleVisibility = NSWindowTitleHidden;
        window.titlebarAppearsTransparent = YES;
        window.releasedWhenClosed = NO;
        auto root = gui::Panel(window);
        auto icon = [NSImageView imageViewWithImage:NSApp.applicationIconImage];
        icon.imageScaling = NSImageScaleProportionallyUpOrDown;
        icon.frame = NSMakeRect((width - 132) / 2, 136, 132, 132);
        [root addSubview:icon];

        auto line = [&](NSString* text, NSFont* font, NSColor* color, CGFloat y) {
            auto label = [NSTextField labelWithString:text];
            label.font = font;
            label.textColor = color;
            label.alignment = NSTextAlignmentCenter;
            label.frame = NSMakeRect(12, y, width - 24, std::ceil(label.fittingSize.height));
            [root addSubview:label];
        };
        auto title = [NSFont systemFontOfSize:26 weight:NSFontWeightSemibold];
        auto rounded = [title.fontDescriptor fontDescriptorWithDesign:NSFontDescriptorSystemDesignRounded];
        line(@"Virtual Wii U", [NSFont fontWithDescriptor:rounded size:26] ?: title, NSColor.labelColor, 100);
        NSString* version = [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"];
        line([@"Version " stringByAppendingString:version ?: @""], [NSFont systemFontOfSize:13],
             NSColor.secondaryLabelColor, 76);
        line(@"Created by RavensClawX", [NSFont systemFontOfSize:13 weight:NSFontWeightMedium],
             NSColor.labelColor, 30);
        [window center];
        self.aboutWindow = window;
    }
    [self.aboutWindow makeKeyAndOrderFront:nil];
}

- (NSArray*)toolbarAllowedItemIdentifiers:(NSToolbar*)toolbar {
    return @[@"Disc", @"Power", @"PowerLED", NSToolbarFlexibleSpaceItemIdentifier,
             @"Screens", NSToolbarFlexibleSpaceItemIdentifier,
             @"Controllers", @"Audio", @"Network", NSToolbarSpaceItemIdentifier, @"Real GamePad"];
}

- (NSArray*)toolbarDefaultItemIdentifiers:(NSToolbar*)toolbar {
    return [self toolbarAllowedItemIdentifiers:toolbar];
}

- (void)selectScreen:(NSSegmentedControl*)control {
    g_ui->settings.view = ViewMode(control.selectedSegment);
    ApplySettings(*g_ui);
}

- (NSToolbarItem*)toolbar:(NSToolbar*)toolbar itemForItemIdentifier:(NSString*)name
    willBeInsertedIntoToolbar:(BOOL)insert {
    auto item = [[NSToolbarItem alloc] initWithItemIdentifier:name];
    item.label = item.toolTip = name;
    item.target = self;
    if ([name isEqual:@"Power"]) {
        item.image = [NSImage imageWithSystemSymbolName:@"power" accessibilityDescription:@"Power"];
        item.action = @selector(consolePower:);
        item.visibilityPriority = NSToolbarItemVisibilityPriorityHigh;
        item.autovalidates = NO;
        self.powerItem = item;
    } else if ([name isEqual:@"PowerLED"]) {
        self.powerLed = [[VirtualWiiULedView alloc] initWithFrame:NSMakeRect(0, 0, 14, 22)];
        item.label = @"Power Indicator";
        item.toolTip = nil;
        item.view = self.powerLed;
        item.bordered = NO;
        item.visibilityPriority = NSToolbarItemVisibilityPriorityHigh;
    } else if ([name isEqual:@"Screens"]) {
        auto symbol = [](NSString* icon, NSString* label) {
            return [NSImage imageWithSystemSymbolName:icon accessibilityDescription:label];
        };
        self.screens = [NSSegmentedControl segmentedControlWithImages:@[
            symbol(@"rectangle.split.1x2", @"Both Screens"), symbol(@"tv", @"TV"),
            GamePadGlyph(NO, @"GamePad")] trackingMode:NSSegmentSwitchTrackingSelectOne
            target:self action:@selector(selectScreen:)];
        self.screens.selectedSegment = int(g_ui->settings.view);
        for (NSInteger i = 0; i < 3; ++i) {
            [self.screens setWidth:40 forSegment:i];
            [self.screens setToolTip:@[@"Both Screens", @"TV", @"GamePad"][i] forSegment:i];
        }
        self.screens.accessibilityLabel = @"Screen Layout";
        item.label = item.toolTip = @"Screen Layout";
        item.visibilityPriority = NSToolbarItemVisibilityPriorityHigh;
        item.view = self.screens;
        self.screensItem = item;
    } else if ([name isEqual:@"Controllers"]) {
        item.label = item.toolTip = @"Input";
        item.image = [NSImage imageWithSystemSymbolName:@"gamecontroller" accessibilityDescription:item.label];
        item.action = @selector(inputSettings:);
    } else if ([name isEqual:@"Audio"]) {
        item.image = [NSImage imageWithSystemSymbolName:@"speaker.wave.2" accessibilityDescription:name];
        item.action = @selector(audioSettings:);
    } else if ([name isEqual:@"Network"]) {
        item.label = item.toolTip = @"GamePad Connection";
        item.image = [NSImage imageWithSystemSymbolName:@"wifi" accessibilityDescription:item.label];
        item.action = @selector(networkSettings:);
    } else if ([name isEqual:@"Real GamePad"]) {
        // Appears while a supported USB Wi-Fi adapter is plugged in (or while it is in use). A toggle, as in the
        // system's own toolbars: tinted glass while the real GamePad is the one in use.
        item.image = [NSImage imageWithSystemSymbolName:@"antenna.radiowaves.left.and.right"
                               accessibilityDescription:name];
        item.action = @selector(toggleRealPad:);
        item.visibilityPriority = NSToolbarItemVisibilityPriorityHigh;
        item.autovalidates = NO;
        self.realPad = item;
        [self updateRealPad];
    } else {
        item.toolTip = item.label = @"Insert Disc";
        item.image = [NSImage imageWithSystemSymbolName:@"opticaldisc" accessibilityDescription:item.label];
        item.action = @selector(insertDisc:);
    }
    return item;
}

- (void)toggleRealPad:(id)sender {
    gui::ToggleRealGamePad(*g_ui, (__bridge NSWindow*)g_ui->window->NativeWindow());
}

- (void)updateRealPad {
    NSToolbarItem* item = self.realPad;
    if (!item || !g_ui) return;
    const auto& adapters = gui::RealGamePadAdapters();
    const bool real = g_ui->settings.gamepad == GamepadMode::UsbWifi;
    const bool switching = g_ui->restart;
    item.hidden = !real && adapters.empty();
    item.style = real ? NSToolbarItemStyleProminent : NSToolbarItemStylePlain;
    item.enabled = !switching && (real || !adapters.empty());
    item.label = @"Real GamePad";
    item.toolTip = real ? (adapters.empty() ? @"Adapter Not Connected" : @"Use Built-in GamePad") : @"Connect Real GamePad";
}

- (void)inputSettings:(id)sender { ShowInputSettings(*g_ui); }
- (void)audioSettings:(id)sender { ShowAudioSettings(*g_ui); }
- (void)networkSettings:(id)sender { ShowNetworkSettings(*g_ui); }
- (void)downloadSystem:(id)sender { gui::ShowDownloaderWindow(*g_ui); }

- (void)showDataFolder:(id)sender {
    if (!g_ui->dataFolder.empty()) [NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:Str(g_ui->dataFolder)]];
}

- (NSString*)screenshotFolder {
    NSString* dir = [[NSSearchPathForDirectoriesInDomains(NSPicturesDirectory, NSUserDomainMask, YES).firstObject
        stringByAppendingPathComponent:@"Virtual Wii U"] copy];
    [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
    return dir;
}

- (void)screenshot:(id)sender {
    NSDateFormatter* f = [NSDateFormatter new];
    f.dateFormat = @"yyyy-MM-dd 'at' HH.mm.ss";
    NSString* prefix = [[self screenshotFolder] stringByAppendingPathComponent:[f stringFromDate:NSDate.date]];
    g_ui->frontend->RequestScreenshot(prefix.UTF8String);
}

- (void)showScreenshots:(id)sender { [NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:[self screenshotFolder]]]; }

- (void)viewMode:(NSMenuItem*)sender { g_ui->settings.view = ViewMode(sender.tag); ApplySettings(*g_ui); }
- (void)fullScreen:(id)sender {
    if (NSWindow* w = (__bridge NSWindow*)g_ui->window->NativeWindow()) [w toggleFullScreen:nil];
}

// ---- Disc & Removable Media
- (void)insertDisc:(id)sender {
    NSOpenPanel* p = [NSOpenPanel openPanel];
    p.message = @"Choose a Wii U disc image. Keep its key in the same folder.";
    p.allowedContentTypes = @[[UTType typeWithFilenameExtension:@"wud"], [UTType typeWithFilenameExtension:@"wux"]];
    if ([p runModal] == NSModalResponseOK && p.URL) {
        console::TheDiscSlot().Insert(p.URL.path.UTF8String);
        RefreshOpenWindows(*g_ui);
    }
}

- (void)consoleEject:(id)sender {
    g_ui->frontend->consoleEject.fetch_add(1);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 150 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ RefreshOpenWindows(*g_ui); });
}

- (void)insertMedia:(NSMenuItem*)sender {
    const bool usb = (sender.tag == 1);
    NSOpenPanel* p = [NSOpenPanel openPanel];
    p.message = usb ? @"Choose a USB drive image."
                    : @"Choose a FAT32 SD card image.";
    p.allowedContentTypes = @[ UTTypeData ];
    if ([p runModal] != NSModalResponseOK || !p.URL) return;
    (usb ? g_ui->settings.usbDrive : g_ui->settings.sdCard) = p.URL.path.UTF8String;
    (usb ? console::TheUsbPort() : console::TheSdSlot()).Insert(p.URL.path.UTF8String);
    ApplySettings(*g_ui);
}

- (void)removeMedia:(NSMenuItem*)sender {
    const bool usb = (sender.tag == 1);
    (usb ? g_ui->settings.usbDrive : g_ui->settings.sdCard).clear();
    (usb ? console::TheUsbPort() : console::TheSdSlot()).Remove();
    ApplySettings(*g_ui);
}

// ---- Console & Hardware Buttons
- (void)consolePower:(id)sender {
    if (g_ui->restart || g_ui->frontend->quit.load()) return;
    g_ui->frontend->consolePower.fetch_add(1);
}
- (void)consoleSync:(id)sender { g_ui->frontend->consoleSync.fetch_add(1); }
- (void)gamePadAccess:(id)sender { gui::ShowGamePadAccess(false); }
- (void)padPower:(id)sender { g_ui->padPowerUntil = HostSeconds() + 0.4; }
- (void)padSync:(id)sender { gamepad::PressSync(); }
- (void)padTv:(id)sender { gamepad::PressTv(); }
- (void)padVolumeUp:(id)sender { PadVolumeStep(*g_ui, 1); }
- (void)padVolumeDown:(id)sender { PadVolumeStep(*g_ui, -1); }
- (void)padHeadphones:(id)sender { gamepad::Headphones(!gamepad::HeadphonesIn()); RefreshOpenWindows(*g_ui); }
- (void)padCharger:(id)sender { gamepad::Charger(!gamepad::ChargerIn()); RefreshOpenWindows(*g_ui); }
- (void)padBattery:(NSMenuItem*)sender { g_ui->settings.padBattery = int(sender.tag); ApplySettings(*g_ui); }

- (void)scanAmiibo:(id)sender {
    NSOpenPanel* p = [NSOpenPanel openPanel];
    p.message = @"Choose an amiibo file.";
    p.allowedContentTypes = @[ UTTypeData ];
    if ([p runModal] == NSModalResponseOK && p.URL) gamepad::Tag(p.URL.path.UTF8String);
}

- (void)removeAmiibo:(id)sender { gamepad::Tag(nullptr); }

- (BOOL)validateMenuItem:(NSMenuItem*)item {
    const SEL a = item.action;
    const bool pad = gamepad::Running();
    if (a == @selector(fullScreen:)) {
        NSWindow* w = (__bridge NSWindow*)g_ui->window->NativeWindow();
        item.title = w.styleMask & NSWindowStyleMaskFullScreen ? @"Exit Full Screen" : @"Enter Full Screen";
    }
    if (a == @selector(gamePadAccess:)) return g_ui->settings.gamepad == GamepadMode::BuiltIn && !NSApp.modalWindow;
    if (a == @selector(toggleRealPad:)) {
        const bool real = g_ui->settings.gamepad == GamepadMode::UsbWifi;
        item.state = real ? NSControlStateValueOn : NSControlStateValueOff;
        return !g_ui->restart && (real || !gui::RealGamePadAdapters().empty());
    }
    if (a == @selector(viewMode:)) {
        // Only the TV has a picture without the built-in GamePad.
        const bool builtIn = g_ui->settings.gamepad == GamepadMode::BuiltIn;
        const int view = builtIn ? int(g_ui->settings.view) : int(ViewMode::Tv);
        item.state = item.tag == view ? NSControlStateValueOn : NSControlStateValueOff;
        return builtIn;
    }
    if (a == @selector(removeMedia:)) {
        const bool usb = item.tag == 1;
        auto& slot = usb ? console::TheUsbPort() : console::TheSdSlot();
        uint32_t generation = 0;
        NSString* file = Str(slot.Current(generation));
        item.title = file.length ? [NSString stringWithFormat:usb ? @"Disconnect “%@”" : @"Remove “%@”", file.lastPathComponent]
                                 : (usb ? @"Disconnect USB Drive" : @"Remove SD Card");
        return file.length != 0;
    }
    if (a == @selector(padBattery:)) { item.state = (item.tag == g_ui->settings.padBattery) ? NSControlStateValueOn : NSControlStateValueOff; return pad; }
    if (a == @selector(padHeadphones:)) { item.state = gamepad::HeadphonesIn() ? NSControlStateValueOn : NSControlStateValueOff; return pad; }
    if (a == @selector(padCharger:)) { item.state = gamepad::ChargerIn() ? NSControlStateValueOn : NSControlStateValueOff; return pad; }
    if (a == @selector(padPower:) || a == @selector(padSync:) || a == @selector(padTv:) ||
        a == @selector(padVolumeUp:) || a == @selector(padVolumeDown:)) {
        const bool mapped = g_ui->settings.gamepad == GamepadMode::BuiltIn &&
                            g_ui->input.active == EmulatedController::GamePad && !g_ui->settings.usbKeyboard;
        const int key = mapped ? g_ui->input.gamepad.keys[size_t(item.tag)] : 0;
        NSString* title = item.representedObject;
        item.title = key ? [NSString stringWithFormat:@"%@  (%@)", title, Str(KeyName(key))] : title;
        return pad;
    }
    if (a == @selector(scanAmiibo:) || a == @selector(removeAmiibo:)) return pad;
    return YES;
}

@end

namespace {

VirtualWiiUMenuController* g_menu = nil;

NSMenuItem* Item(NSMenu* menu, NSString* title, SEL action, NSString* key,
                 NSEventModifierFlags mods = NSEventModifierFlagCommand, NSInteger tag = 0) {
    NSMenuItem* it = [[NSMenuItem alloc] initWithTitle:title action:action keyEquivalent:key];
    it.keyEquivalentModifierMask = mods;
    it.target = g_menu;
    it.tag = tag;
    [menu addItem:it];
    return it;
}

// SDL handles button holds and releases. Show the binding without registering an AppKit shortcut.
void PadButton(NSMenu* menu, NSString* title, SEL action, int control) {
    Item(menu, title, action, @"", 0, control).representedObject = title;
}

NSMenu* Submenu(NSMenu* parent, NSString* title) {
    NSMenuItem* top = [[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""];
    NSMenu* m = [[NSMenu alloc] initWithTitle:title];
    top.submenu = m;
    [parent addItem:top];
    return m;
}

} // namespace

namespace app {

double HostSeconds() { return NSProcessInfo.processInfo.systemUptime; }

void UpdateToolbar(Ui& ui, bool stopping) {
    @autoreleasepool {
        gui::UpdatePairingStatus();
        const uint32_t raw = ui.frontend->lamps.load(std::memory_order_relaxed);
        const auto colour = console::Lamps::Colour(raw & 0xFFu);
        const bool pulsing = ((raw >> 8) & 1u) != 0;
        [g_menu.powerLed setColour:colour pulsing:pulsing];
        g_menu.powerItem.enabled = !stopping && !ui.restart && !ui.frontend->quit.load();
        if (stopping && ui.restart) [g_menu updateRealPad];
    }
}

void ApplySettings(Ui& ui) {
    const bool hideVirtualPad = (ui.settings.gamepad == GamepadMode::UsbWifi || ui.settings.gamepad == GamepadMode::None);
    [g_menu updateRealPad];
    const ViewMode effectiveView = hideVirtualPad ? ViewMode::Tv : ui.settings.view;
    g_menu.screens.selectedSegment = int(effectiveView);
    g_menu.screensItem.hidden = ui.settings.gamepad != GamepadMode::BuiltIn;   // only the TV to show
    if (ui.audio) {
        ui.audio->SetTvVolume(ui.settings.tvVolume);
        ui.audio->SetSpeakers(ui.settings.speakers != 2, ui.settings.speakers != 1);
    }
    if (ui.window) {
        ui.window->SetViewMode(effectiveView);
        ui.window->SetInputConfig(ui.input);
        ui.window->SetUsbKeyboard(ui.settings.usbKeyboard);
    }
    console::TheUsbKeyboard().SetConnected(ui.settings.usbKeyboard);
    gamepad::Battery(ui.settings.padBattery);
    gamepad::SetVolume(ui.settings.padVolume);
    ui.settings.Save();
    ui.input.Save();
    RefreshOpenWindows(ui);
}

void PadVolumeStep(Ui& ui, int steps) {
    gamepad::Volume(steps);
    ui.settings.padVolume = gamepad::VolumeSlider();
    ui.settings.Save();
    RefreshOpenWindows(ui);
}

void RefreshOpenWindows(Ui& ui) {
    gui::RefreshSettingsWindows(ui);
    gui::RefreshInputSettingsWindow(ui);
}

void InstallMenus(Ui& ui) {
    @autoreleasepool {
        g_ui = &ui;
        if (!g_menu) g_menu = [VirtualWiiUMenuController new];
        constexpr NSEventModifierFlags shiftCommand = NSEventModifierFlagCommand | NSEventModifierFlagShift;
        NSMenu* bar = [[NSMenu alloc] initWithTitle:@"Main"];

        // 1. Virtual Wii U (standard macOS app menu)
        NSMenu* appMenu = Submenu(bar, @"Virtual Wii U");
        Item(appMenu, @"About Virtual Wii U", @selector(about:), @"");
        [appMenu addItem:NSMenuItem.separatorItem];
        Item(appMenu, @"Input…", @selector(inputSettings:), @"i");
        Item(appMenu, @"Audio…", @selector(audioSettings:), @"a", shiftCommand);
        Item(appMenu, @"GamePad Connection…", @selector(networkSettings:), @"n", shiftCommand);
        [appMenu addItem:NSMenuItem.separatorItem];
        Item(appMenu, @"Install System Software…", @selector(downloadSystem:), @"");
        [appMenu addItem:NSMenuItem.separatorItem];
        Item(appMenu, @"Hide Virtual Wii U", @selector(hide:), @"h").target = NSApp;
        Item(appMenu, @"Hide Others", @selector(hideOtherApplications:), @"h", NSEventModifierFlagCommand | NSEventModifierFlagOption).target = NSApp;
        Item(appMenu, @"Show All", @selector(unhideAllApplications:), @"").target = NSApp;
        [appMenu addItem:NSMenuItem.separatorItem];
        Item(appMenu, @"Quit Virtual Wii U", @selector(terminate:), @"q").target = NSApp;

        // 2. File (media, screenshots, folders)
        NSMenu* file = Submenu(bar, @"File");
        Item(file, @"Close Window", @selector(performClose:), @"w").target = nil;
        [file addItem:NSMenuItem.separatorItem];
        Item(file, @"Insert Disc…", @selector(insertDisc:), @"o");
        Item(file, @"Eject Disc", @selector(consoleEject:), @"e");
        [file addItem:NSMenuItem.separatorItem];
        NSMenu* sd = Submenu(file, @"SD Card");
        Item(sd, @"Insert SD Card…", @selector(insertMedia:), @"", 0, 0);
        Item(sd, @"Remove SD Card", @selector(removeMedia:), @"", 0, 0);
        NSMenu* usb = Submenu(file, @"USB Drive");
        Item(usb, @"Connect USB Drive…", @selector(insertMedia:), @"", 0, 1);
        Item(usb, @"Disconnect USB Drive", @selector(removeMedia:), @"", 0, 1);
        [file addItem:NSMenuItem.separatorItem];
        Item(file, @"Take Screenshot", @selector(screenshot:), @"s");
        Item(file, @"Open Screenshots Folder", @selector(showScreenshots:), @"s", shiftCommand);
        Item(file, @"Open System Data Folder", @selector(showDataFolder:), @"");

        auto edit = Submenu(bar, @"Edit");
        Item(edit, @"Undo", @selector(undo:), @"z").target = nil;
        Item(edit, @"Redo", @selector(redo:), @"z", NSEventModifierFlagCommand | NSEventModifierFlagShift).target = nil;
        [edit addItem:NSMenuItem.separatorItem];
        Item(edit, @"Cut", @selector(cut:), @"x").target = nil;
        Item(edit, @"Copy", @selector(copy:), @"c").target = nil;
        Item(edit, @"Paste", @selector(paste:), @"v").target = nil;
        Item(edit, @"Select All", @selector(selectAll:), @"a").target = nil;

        NSMenu* view = Submenu(bar, @"View");
        NSMenu* console = Submenu(bar, @"Console");
        Item(view, @"Both Screens", @selector(viewMode:), @"1", NSEventModifierFlagCommand, 0);
        Item(view, @"TV Only", @selector(viewMode:), @"2", NSEventModifierFlagCommand, 1);
        Item(view, @"GamePad Only", @selector(viewMode:), @"3", NSEventModifierFlagCommand, 2);
        [view addItem:NSMenuItem.separatorItem];
        Item(view, @"Enter Full Screen", @selector(fullScreen:), @"f", NSEventModifierFlagCommand | NSEventModifierFlagControl);

        // 4. Console (physical hardware buttons, GamePad state, pairing, NFC)
        Item(console, @"Press Power", @selector(consolePower:), @"p");
        Item(console, @"Press Sync", @selector(consoleSync:), @"y");
        Item(console, @"Press Eject", @selector(consoleEject:), @"");
        NSMenu* pad = Submenu(bar, @"GamePad");
        PadButton(pad, @"Press Power", @selector(padPower:), pad_ctrl::Power);
        PadButton(pad, @"Press Sync", @selector(padSync:), pad_ctrl::Sync);
        PadButton(pad, @"Press TV", @selector(padTv:), pad_ctrl::Tv);
        [pad addItem:NSMenuItem.separatorItem];
        PadButton(pad, @"Volume Up", @selector(padVolumeUp:), pad_ctrl::VolUp);
        PadButton(pad, @"Volume Down", @selector(padVolumeDown:), pad_ctrl::VolDown);
        Item(pad, @"Headphones Plugged In", @selector(padHeadphones:), @"");
        Item(pad, @"AC Adapter Connected", @selector(padCharger:), @"");
        NSMenu* bat = Submenu(pad, @"Battery Level");
        Item(bat, @"Full", @selector(padBattery:), @"", 0, 6);
        Item(bat, @"Medium", @selector(padBattery:), @"", 0, 4);
        Item(bat, @"Low", @selector(padBattery:), @"", 0, 2);
        Item(bat, @"Empty", @selector(padBattery:), @"", 0, 1);
        [pad addItem:NSMenuItem.separatorItem];
        NSMenu* nfc = pad;
        Item(nfc, @"Scan amiibo…", @selector(scanAmiibo:), @"b");
        Item(nfc, @"Remove amiibo", @selector(removeAmiibo:), @"b", shiftCommand);
        [pad addItem:NSMenuItem.separatorItem];
        Item(pad, @"Camera & Microphone…", @selector(gamePadAccess:), @"");
        Item(pad, @"Use Real GamePad", @selector(toggleRealPad:), @"");

        // 5. Window
        NSMenu* window = Submenu(bar, @"Window");

        Item(window, @"Minimize", @selector(performMiniaturize:), @"m").target = nil;
        Item(window, @"Zoom", @selector(performZoom:), @"").target = nil;
        NSApp.windowsMenu = window;

        // 6. Help
        NSMenu* help = Submenu(bar, @"Help");
        Item(help, @"Input…", @selector(inputSettings:), @"");
        NSApp.helpMenu = help;

        NSApp.mainMenu = bar;
        NSWindow* w = (__bridge NSWindow*)ui.window->NativeWindow();
        w.titleVisibility = NSWindowTitleHidden;
        w.toolbarStyle = NSWindowToolbarStyleUnified;
        w.titlebarAppearsTransparent = YES;
        w.titlebarSeparatorStyle = NSTitlebarSeparatorStyleNone;
        auto toolbar = [[NSToolbar alloc] initWithIdentifier:@"Virtual-Wii-U"];
        toolbar.delegate = g_menu;
        toolbar.displayMode = NSToolbarDisplayModeIconOnly;
        toolbar.centeredItemIdentifiers = [NSSet setWithObject:@"Screens"];
        w.toolbar = toolbar;
        gui::WatchRealGamePadAdapters(^{
            [g_menu updateRealPad];
            RefreshOpenWindows(*g_ui);
        });
        // The toolbar sets the stage's top inset: fit the window to it.
        ui.window->Reshape();
        ApplySettings(ui);
    }
}

void ShowInputSettings(Ui& ui) {
    g_ui = &ui;
    gui::ShowInputSettingsWindow(ui);
}

void ShowAudioSettings(Ui& ui) {
    g_ui = &ui;
    gui::ShowAudioSettings(ui);
}

void ShowNetworkSettings(Ui& ui) {
    g_ui = &ui;
    gui::ShowNetworkSettings(ui);
}

void ShowAlert(const std::string& title, const std::string& text) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        NSAlert* a = [NSAlert new];
        a.messageText = Str(title);
        a.informativeText = Str(text);
        [NSApp activateIgnoringOtherApps:YES];
        [a runModal];
    }
}

} // namespace app
