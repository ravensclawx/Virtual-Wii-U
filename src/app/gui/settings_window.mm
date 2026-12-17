#include "app/gui/design.h"
#import <Cocoa/Cocoa.h>
#include "app/gui/settings_window.h"
#include "app/gui/real_gamepad.h"
#include <cmath>

using namespace app;

namespace {

NSString* Str(const std::string& s) { return [NSString stringWithUTF8String:s.c_str()] ?: @""; }

NSWindow* MakeSettingsWindow(NSString* title, CGFloat width, id<NSWindowDelegate> delegate) {
    auto w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, width, 200)
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
        backing:NSBackingStoreBuffered defer:NO];
    w.title = title;
    w.releasedWhenClosed = NO;
    w.delegate = delegate;
    gui::Panel(w);
    return w;
}

NSPopUpButton* MakePopup(NSArray* values, id target, SEL action, CGFloat width = 200) {
    auto control = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(0, 0, width, 26) pullsDown:NO];
    [control addItemsWithTitles:values];
    control.target = target;
    control.action = action;
    return control;
}

} // namespace

// ---- Audio Window
@interface VirtualWiiUAudioWindow : NSObject <NSWindowDelegate>
@property(assign) Ui* ui;
@property(strong) NSWindow* window;
@property(strong) NSPopUpButton* speakers;
@property(strong) NSSlider* tvVolume;
@property(strong) NSTextField* tvVolumeLabel;
@property(strong) NSSlider* padVolume;
@property(strong) NSTextField* padVolumeLabel;
@property(strong) NSPopUpButton* tvSound;
@end

@implementation VirtualWiiUAudioWindow

- (void)build {
    const CGFloat W = 500;
    self.window = MakeSettingsWindow(@"Audio", W, self);

    auto volume = [&](NSString* title, NSTextField* __strong* label) {
        auto slider = [NSSlider sliderWithValue:1 minValue:0 maxValue:1 target:self action:@selector(audioChanged:)];
        slider.frame = NSMakeRect(0, 0, 168, 22);
        slider.accessibilityLabel = title;
        *label = [NSTextField labelWithString:@"100%"];
        (*label).font = [NSFont monospacedDigitSystemFontOfSize:13 weight:NSFontWeightRegular];
        (*label).textColor = NSColor.secondaryLabelColor;
        (*label).alignment = NSTextAlignmentRight;
        (*label).frame = NSMakeRect(0, 0, 40, 17);
        return slider;
    };

    auto form = [[VirtualWiiUForm alloc] initWithWidth:W];
    [form section:@"Playback"];
    self.speakers = MakePopup(@[@"TV and GamePad", @"TV Only", @"GamePad Only"], self, @selector(audioChanged:));
    [form row:@"Audio Source" control:self.speakers];
    self.tvSound = MakePopup(@[@"Stereo", @"5.1 Surround"], self, @selector(audioChanged:));
    [form row:@"TV Audio Format" control:self.tvSound];
    [form footer:@"Changes to the TV audio format take effect the next time the console starts."];

    [form section:@"Volume"];
    NSTextField* label = nil;
    self.tvVolume = volume(@"TV Volume", &label);
    self.tvVolumeLabel = label;
    [form row:@"TV" controls:@[self.tvVolume, self.tvVolumeLabel]];
    self.padVolume = volume(@"GamePad Volume", &label);
    self.padVolumeLabel = label;
    [form row:@"GamePad" controls:@[self.padVolume, self.padVolumeLabel]];
    [form relayout];

    [self.window setContentSize:form.frame.size];
    [self.window.contentView addSubview:form];
    [self.window center];
}

- (void)refresh {
    if (!self.window || !self.ui) return;
    const Settings& s = self.ui->settings;
    auto percent = [](double v) { return [NSString stringWithFormat:@"%d%%", int(v * 100 + 0.5)]; };

    [self.speakers selectItemAtIndex:s.speakers];
    self.tvVolume.doubleValue = s.tvVolume;
    self.tvVolumeLabel.stringValue = percent(s.tvVolume);
    // The GamePad's own volume slider, which its firmware reads.
    self.padVolume.doubleValue = s.padVolume / 255.0;
    self.padVolumeLabel.stringValue = percent(s.padVolume / 255.0);
    [self.tvSound selectItemAtIndex:s.tvSurround ? 1 : 0];
}

- (void)audioChanged:(id)sender {
    if (!self.ui) return;
    Settings& s = self.ui->settings;
    s.tvVolume = self.tvVolume.floatValue;
    s.padVolume = int(std::lround(self.padVolume.doubleValue * 255));
    s.speakers = int(self.speakers.indexOfSelectedItem);
    s.tvSurround = (self.tvSound.indexOfSelectedItem == 1);
    ApplySettings(*self.ui);
}

@end

// ---- Network Window
@interface VirtualWiiUNetworkWindow : NSObject <NSWindowDelegate>
@property(assign) Ui* ui;
@property(strong) NSWindow* window;
@property(strong) NSPopUpButton* usbWifiPop;
@end

@implementation VirtualWiiUNetworkWindow

- (void)build {
    const CGFloat W = 500;
    self.window = MakeSettingsWindow(@"GamePad Connection", W, self);

    auto form = [[VirtualWiiUForm alloc] initWithWidth:W];
    [form section:@"Real GamePad"];
    self.usbWifiPop = MakePopup(@[@"No Adapter Found"], self, @selector(usbWifiChanged:), 230);
    [form row:@"USB Wi-Fi Adapter" control:self.usbWifiPop];
    [form footer:@"Connect a supported 5 GHz USB Wi-Fi adapter, then choose Real GamePad in the toolbar. Switching GamePads restarts the console."];
    [form relayout];

    [self.window setContentSize:form.frame.size];
    [self.window.contentView addSubview:form];
    [self.window center];
}

- (void)refresh {
    if (!self.window || !self.ui) return;
    [self populateUsbAdapters];
}

- (void)populateUsbAdapters {
    const auto& adapters = gui::RealGamePadAdapters();
    [self.usbWifiPop removeAllItems];
    const uint32_t savedLoc = self.ui ? self.ui->settings.usbWifiLocation : 0;
    if (adapters.empty()) {
        [self.usbWifiPop addItemWithTitle:@"No Adapter Found"];
        self.usbWifiPop.lastItem.tag = 0;
        self.usbWifiPop.enabled = NO;
        return;
    }
    self.usbWifiPop.enabled = YES;
    [self.usbWifiPop addItemWithTitle:@"Automatic"];
    self.usbWifiPop.lastItem.tag = 0;
    NSInteger selIdx = 0;
    for (const auto& a : adapters) {
        NSString* title = Str(a.displayName);
        for (int n = 2; [self.usbWifiPop itemWithTitle:title]; ++n)   // two of the same kind
            title = [NSString stringWithFormat:@"%@ (%d)", Str(a.displayName), n];
        [self.usbWifiPop addItemWithTitle:title];
        self.usbWifiPop.lastItem.tag = NSInteger(a.locationId);
        if (savedLoc != 0 && a.locationId == savedLoc) selIdx = self.usbWifiPop.numberOfItems - 1;
    }
    [self.usbWifiPop selectItemAtIndex:selIdx];
}

- (void)usbWifiChanged:(id)sender {
    if (!self.ui) return;
    self.ui->settings.usbWifiLocation = uint32_t(self.usbWifiPop.selectedItem.tag);
    ApplySettings(*self.ui);
}
@end

namespace app::gui {

namespace {
VirtualWiiUAudioWindow* g_audioWin = nil;
VirtualWiiUNetworkWindow* g_networkWin = nil;
}

void ShowAudioSettings(Ui& ui) {
    @autoreleasepool {
        if (!g_audioWin) {
            g_audioWin = [VirtualWiiUAudioWindow new];
            g_audioWin.ui = &ui;
            [g_audioWin build];
        }
        g_audioWin.ui = &ui;
        [g_audioWin refresh];
        [g_audioWin.window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
    }
}

void ShowNetworkSettings(Ui& ui) {
    @autoreleasepool {
        if (!g_networkWin) {
            g_networkWin = [VirtualWiiUNetworkWindow new];
            g_networkWin.ui = &ui;
            [g_networkWin build];
        }
        g_networkWin.ui = &ui;
        [g_networkWin refresh];
        [g_networkWin.window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
    }
}

void RefreshSettingsWindows(Ui& ui) {
    @autoreleasepool {
        if (g_audioWin) {
            g_audioWin.ui = &ui;
            [g_audioWin refresh];
        }
        if (g_networkWin) {
            g_networkWin.ui = &ui;
            [g_networkWin refresh];
        }
    }
}

} // namespace app::gui
