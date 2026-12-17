#include "app/gui/design.h"
#import <Cocoa/Cocoa.h>
#include "app/gui/input_window.h"
#include "app/window.h"
#include "app/frontend.h"
#include "gamepad/gamepad.h"
#include "remote/wii_remote.h"
#include <algorithm>
#include <vector>

using namespace app;

namespace {

NSString* Str(const std::string& s) { return [NSString stringWithUTF8String:s.c_str()] ?: @""; }

NSTextField* Label(NSString* text, NSRect r, BOOL small = NO, NSTextAlignment align = NSTextAlignmentLeft) {
    NSTextField* l = [NSTextField labelWithString:text];
    l.frame = r;
    l.alignment = align;
    if (small) {
        l.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
        l.textColor = NSColor.secondaryLabelColor;
    }
    return l;
}

} // namespace

@class VirtualWiiUInputController;

// NSWindow subclass that intercepts keyDown while capturing a binding (so Space, Return, Tab, arrows, Esc work cleanly).
@interface VirtualWiiUCaptureWindow : NSWindow
@property(weak) VirtualWiiUInputController* inputController;
@end

// NSButton subclass that supports right-click to clear a control's binding.
@interface VirtualWiiUBindButton : NSButton
@property(weak) VirtualWiiUInputController* inputController;
@property(assign) int controlIndex;
@end

@interface VirtualWiiUInputController : NSObject <NSWindowDelegate, NSToolbarDelegate, NSMenuItemValidation>
@property(assign) Ui* ui;
@property(strong) VirtualWiiUCaptureWindow* window;
@property(strong) NSSegmentedControl* controllerSeg;
@property(assign) NSInteger tabShift;   // 1 while the GamePad's tab is left out (a real GamePad in use), else 0
@property(strong) NSPopUpButton* profilePop;
@property(strong) NSButton* syncBtn;
@property(strong) NSView* gridContainer;
@property(strong) NSMutableArray<VirtualWiiUBindButton*>* bindButtons;
@property(strong) NSSwitch* nunchukBox;
@property(strong) NSSwitch* pointerBox;
@property(strong) NSSwitch* usbKeyboardBox;

@property(strong) NSTextField* statusLabel;
@property(assign) EmulatedController activeType;
@property(assign) BOOL showingUsbKeyboard;
@property(assign) int capturingSlot; // -1 when not listening
- (BOOL)handleKeyDown:(NSEvent*)event;
- (void)clearSlot:(int)index;
@end

@implementation VirtualWiiUCaptureWindow
- (void)sendEvent:(NSEvent*)event {
    if (event.type == NSEventTypeKeyDown && self.inputController && self.inputController.capturingSlot >= 0 &&
        (event.modifierFlags & NSEventModifierFlagCommand) == 0) {
        if ([self.inputController handleKeyDown:event]) return;
    }
    [super sendEvent:event];
}
@end

@implementation VirtualWiiUBindButton
- (void)rightMouseDown:(NSEvent*)event {
    if (self.inputController) [self.inputController clearSlot:self.controlIndex];
}
@end

@implementation VirtualWiiUInputController

- (instancetype)init {
    if ((self = [super init])) {
        _activeType = EmulatedController::GamePad;
        _capturingSlot = -1;
        _bindButtons = [NSMutableArray new];
    }
    return self;
}

- (ControllerConfig&)currentConfig {
    return self.ui->input.For(self.activeType);
}

- (NSArray*)toolbarAllowedItemIdentifiers:(NSToolbar*)toolbar {
    return @[NSToolbarFlexibleSpaceItemIdentifier, @"Controller", NSToolbarFlexibleSpaceItemIdentifier, @"Profile", @"Actions"];
}
- (NSArray*)toolbarDefaultItemIdentifiers:(NSToolbar*)toolbar { return [self toolbarAllowedItemIdentifiers:toolbar]; }

- (NSToolbarItem*)toolbar:(NSToolbar*)toolbar itemForItemIdentifier:(NSString*)name willBeInsertedIntoToolbar:(BOOL)insert {
    if ([name isEqual:@"Actions"]) {
        auto item = [[NSMenuToolbarItem alloc] initWithItemIdentifier:name];
        item.label = item.toolTip = @"Profiles";
        item.image = [NSImage imageWithSystemSymbolName:@"ellipsis" accessibilityDescription:item.label];
        item.showsIndicator = NO;
        auto menu = [[NSMenu alloc] initWithTitle:@"Profiles"];
        [menu addItemWithTitle:@"Save Profile As…" action:@selector(saveProfile:) keyEquivalent:@""].target = self;
        [menu addItemWithTitle:@"Delete Profile" action:@selector(deleteProfile:) keyEquivalent:@""].target = self;
        [menu addItem:NSMenuItem.separatorItem];
        [menu addItemWithTitle:@"Restore Defaults" action:@selector(resetDefaults:) keyEquivalent:@""].target = self;
        item.menu = menu;
        return item;
    }
    auto item = [[NSToolbarItem alloc] initWithItemIdentifier:name];
    item.label = name;
    if ([name isEqual:@"Controller"]) {
        item.view = self.controllerSeg;
    } else {
        item.toolTip = @"Profile";
        item.view = self.profilePop;
    }
    return item;
}

- (BOOL)validateMenuItem:(NSMenuItem*)item {
    if (self.showingUsbKeyboard) return NO;
    if (item.action == @selector(deleteProfile:)) return self.profilePop.indexOfSelectedItem > 0;
    return YES;
}

- (void)build {
    const CGFloat W = 740, H = 486;
    VirtualWiiUCaptureWindow* w = [[VirtualWiiUCaptureWindow alloc] initWithContentRect:NSMakeRect(0, 0, W, H)
                                                                styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                                                  backing:NSBackingStoreBuffered defer:NO];
    w.title = @"Input";
    w.titleVisibility = NSWindowTitleHidden;
    w.releasedWhenClosed = NO;
    w.delegate = self;
    w.inputController = self;
    self.window = w;
    NSView* root = gui::Panel(w);

    // ---- Toolbar: which controller the keyboard drives, and its profiles
    self.controllerSeg = [NSSegmentedControl segmentedControlWithLabels:@[ @"GamePad", @"Pro Controller", @"Wii Remote", @"USB Keyboard" ]
                                                           trackingMode:NSSegmentSwitchTrackingSelectOne
                                                                 target:self action:@selector(controllerTabChanged:)];
    self.controllerSeg.selectedSegment = 0;
    self.controllerSeg.segmentDistribution = NSSegmentDistributionFillEqually;
    self.controllerSeg.accessibilityLabel = @"Input Device";
    [self.controllerSeg sizeToFit];
    self.profilePop = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(0, 0, 130, 26) pullsDown:NO];
    self.profilePop.target = self;
    self.profilePop.action = @selector(profileSelected:);
    auto toolbar = [[NSToolbar alloc] initWithIdentifier:@"Virtual-Wii-U-Controllers"];
    toolbar.delegate = self;
    toolbar.displayMode = NSToolbarDisplayModeIconOnly;
    w.toolbar = toolbar;
    w.toolbarStyle = NSWindowToolbarStyleUnified;

    self.syncBtn = [NSButton buttonWithTitle:@"Sync" target:self action:@selector(pressSync:)];
    gui::Action(self.syncBtn);
    self.syncBtn.frame = NSMakeRect(W - 18 - 132, 14, 132, 28);
    [root addSubview:self.syncBtn];

    // ---- Main mapping grid container
    self.gridContainer = [[NSView alloc] initWithFrame:NSMakeRect(18, 56, W - 36, H - 74)];
    [root addSubview:self.gridContainer];

    // ---- Hint status line
    self.statusLabel = Label(@"Click a button to assign a key. Right-click to clear it.",
                             NSMakeRect(22, 20, 550, 16), YES, NSTextAlignmentLeft);
    [root addSubview:self.statusLabel];

    // The toolbar can take part of the content area: keep H points below it.
    for (NSView* v in root.subviews) v.autoresizingMask = NSViewMaxYMargin;
    NSRect frame = w.frame;
    frame.size.height += H - NSHeight(w.contentLayoutRect);
    [w setFrame:frame display:NO];
    [w center];
}

- (void)cancelCapture {
    if (self.capturingSlot < 0) return;
    self.capturingSlot = -1;
    if (self.ui && self.ui->window) self.ui->window->SetCaptureActive(false);
    self.statusLabel.stringValue = @"Click a button to assign a key. Right-click to clear it.";
    [self refreshButtonLabels];
}

- (void)windowWillClose:(NSNotification*)n { [self cancelCapture]; }

- (void)rebuildProfiles {
    [self.profilePop removeAllItems];
    [self.profilePop addItemWithTitle:@"Current Settings"];
    const auto names = ListInputProfiles(self.activeType);
    for (const auto& n : names) [self.profilePop addItemWithTitle:Str(n)];
    [self.profilePop selectItemAtIndex:0];
}

- (void)rebuildGrid {
    for (NSView* sub in [self.gridContainer.subviews copy]) [sub removeFromSuperview];
    [self.bindButtons removeAllObjects];
    self.usbKeyboardBox = nil;
    self.nunchukBox = self.pointerBox = nil;
    auto makeSwitch = [&](SEL action) {
        auto toggle = [[NSSwitch alloc] initWithFrame:NSZeroRect];
        toggle.target = self;
        toggle.action = action;
        return toggle;
    };
    if (self.showingUsbKeyboard) {
        auto form = [[VirtualWiiUForm alloc] initWithWidth:500];
        [form section:@"USB Keyboard"];
        self.usbKeyboardBox = makeSwitch(@selector(usbKeyboardChanged:));
        [form row:@"Use Mac Keyboard" control:self.usbKeyboardBox];
        [form footer:@"Type on your Wii U with your Mac keyboard. Controller key assignments pause while connected. Command shortcuts and GamePad touch still work."];
        [form relayout];
        [form setFrameOrigin:NSMakePoint(std::floor((NSWidth(self.gridContainer.bounds) - NSWidth(form.frame)) / 2),
                                         NSHeight(self.gridContainer.bounds) - NSHeight(form.frame) + 18)];
        [self.gridContainer addSubview:form];
        return;
    }
    const CGFloat width = (NSWidth(self.gridContainer.bounds) - 24) / 3;
    CGFloat tops[] = {NSHeight(self.gridContainer.bounds), NSHeight(self.gridContainer.bounds),
                      NSHeight(self.gridContainer.bounds)};
    auto group = [&](int column, NSString* title, int first, int count) {
        const CGFloat height = 12 + 25 * count;
        const CGFloat x = (width + 12) * column;
        gui::Heading(self.gridContainer, title, x + 6, tops[column] - 19, width - 12);
        tops[column] -= 23;
        tops[column] -= height;
        auto view = gui::Group(self.gridContainer, NSMakeRect(x, tops[column], width, height));
        tops[column] -= 12;
        for (int i = 0; i < count; ++i) {
            const int idx = first + i;
            auto label = Str(ControlLabel(self.activeType, idx));
            CGFloat y = height - 31 - i * 25;
            [view addSubview:Label(label, NSMakeRect(14, y + 3, 74, 19))];
            auto btn = [[VirtualWiiUBindButton alloc] initWithFrame:NSMakeRect(83, y, width - 95, 24)];
            btn.bezelStyle = NSBezelStyleRounded;
            btn.controlSize = NSControlSizeSmall;
            btn.font = [NSFont systemFontOfSize:12];
            btn.accessibilityLabel = [NSString stringWithFormat:@"%@, %@", title, label];
            btn.target = self;
            btn.action = @selector(bindButtonClicked:);
            btn.inputController = self;
            btn.controlIndex = idx;
            [view addSubview:btn];
            [self.bindButtons addObject:btn];
        }
    };
    if (self.activeType == EmulatedController::WiiRemote) {
        group(0, @"Face Buttons", remote_ctrl::A, 4);
        group(0, @"System Buttons", remote_ctrl::Plus, 3);
        // Align the form’s inset section with the mapping cards in this column.
        auto options = [[VirtualWiiUForm alloc] initWithWidth:width + 40];
        [options section:@"Wii Remote Options"];
        self.nunchukBox = makeSwitch(@selector(optionChanged:));
        self.pointerBox = makeSwitch(@selector(optionChanged:));
        [options row:@"Connect Nunchuk" control:self.nunchukBox];
        [options row:@"Use Mouse as Pointer" control:self.pointerBox];
        [options relayout];
        [options setFrameOrigin:NSMakePoint(-20, tops[0] - NSHeight(options.frame) + 18)];
        [self.gridContainer addSubview:options];
        group(1, @"Directional Pad", remote_ctrl::DpadUp, 4);
        group(1, @"Motion", remote_ctrl::Shake, 1);
        group(2, @"Nunchuk Stick", remote_ctrl::NunchukUp, 4);
        group(2, @"Nunchuk Buttons", remote_ctrl::NunchukC, 2);
    } else {
        // Both devices share the first 25 controls in the saved profile.
        static_assert(int(pro_ctrl::Count) == int(pad_ctrl::Power));
        group(0, @"Face Buttons", pad_ctrl::A, 4);
        group(0, @"Directional Pad", pad_ctrl::DpadUp, 4);
        group(1, @"Left Stick", pad_ctrl::LStickUp, 5);
        group(1, @"Right Stick", pad_ctrl::RStickUp, 5);
        group(2, @"Shoulder Buttons", pad_ctrl::L, 4);
        group(0, @"System Buttons", pad_ctrl::Plus, 3);
        if (self.activeType == EmulatedController::GamePad) {
            group(2, @"GamePad Controls", pad_ctrl::Power, 5);
        }
    }
}

- (void)refreshButtonLabels {
    const auto& cfg = [self currentConfig];
    for (VirtualWiiUBindButton* btn in self.bindButtons) {
        const int idx = btn.controlIndex;
        if (idx == self.capturingSlot) {
            btn.title = @"Press a key";
            btn.contentTintColor = NSColor.controlAccentColor;
        } else {
            btn.title = Str(KeyName(cfg.keys[size_t(idx)]));
            btn.toolTip = btn.title;
            btn.contentTintColor = nil;
        }
    }
}

- (void)refresh {
    if (!self.window || !self.ui) return;
    // With a real GamePad (or none built in) the Mac's keys have no GamePad to drive: its tab is left out.
    const NSInteger shift = self.ui->settings.gamepad == GamepadMode::BuiltIn ? 0 : 1;
    if (shift != self.tabShift || self.controllerSeg.segmentCount != 4 - shift) {
        self.tabShift = shift;
        NSArray* labels = @[ @"GamePad", @"Pro Controller", @"Wii Remote", @"USB Keyboard" ];
        self.controllerSeg.segmentCount = 4 - shift;
        for (NSInteger i = 0; i < 4 - shift; ++i) [self.controllerSeg setLabel:labels[NSUInteger(i + shift)] forSegment:i];
        [self.controllerSeg sizeToFit];
        if (shift && !self.showingUsbKeyboard && self.activeType == EmulatedController::GamePad) {
            self.activeType = EmulatedController::ProController;
            self.ui->input.active = self.activeType;
            [self rebuildGrid];
        }
    }
    self.controllerSeg.selectedSegment = (self.showingUsbKeyboard ? 3 : int(self.activeType)) - self.tabShift;
    self.profilePop.hidden = self.showingUsbKeyboard;
    self.syncBtn.hidden = self.showingUsbKeyboard;
    if (self.showingUsbKeyboard) {
        const bool on = self.ui->settings.usbKeyboard;
        self.usbKeyboardBox.state = on ? NSControlStateValueOn : NSControlStateValueOff;
        self.statusLabel.stringValue = @"";
        return;
    }
    [self updatePairingStatus];
    [self rebuildProfiles];
    const auto& cfg = [self currentConfig];
    self.nunchukBox.state = cfg.nunchuk ? NSControlStateValueOn : NSControlStateValueOff;
    self.pointerBox.state = cfg.mousePointer ? NSControlStateValueOn : NSControlStateValueOff;
    if (self.capturingSlot < 0) {
        self.statusLabel.stringValue = self.ui->settings.usbKeyboard
            ? @"Disconnect the USB keyboard to use controller keys."
            : @"Click a button to assign a key. Right-click to clear it.";
    }
    [self refreshButtonLabels];
}

// ---- Actions
- (void)controllerTabChanged:(id)sender {
    [self cancelCapture];
    const NSInteger seg = self.controllerSeg.selectedSegment + self.tabShift;
    self.showingUsbKeyboard = (seg == 3);
    if (!self.showingUsbKeyboard) {
        self.activeType = EmulatedController(seg);
        self.ui->input.active = self.activeType;
    }
    [self rebuildGrid];
    if (self.showingUsbKeyboard) [self refresh];
    else ApplySettings(*self.ui);
}

- (void)usbKeyboardChanged:(id)sender {
    self.ui->settings.usbKeyboard = (self.usbKeyboardBox.state == NSControlStateValueOn);
    ApplySettings(*self.ui);
}

- (remote::Kind)remoteKind {
    return self.activeType == EmulatedController::ProController ? remote::Kind::Pro : remote::Kind::Remote;
}

- (void)updatePairingStatus {
    if (self.showingUsbKeyboard) return;
    if (self.activeType == EmulatedController::GamePad) {
        self.syncBtn.title = @"Sync";
        self.syncBtn.enabled = gamepad::Running();
        self.syncBtn.toolTip = @"Press the GamePad’s Sync button";
        return;
    }
    const auto kind = [self remoteKind];
    const auto& feedback = remote::TheFeedback(kind);
    const bool linked = feedback.linked.load();
    const bool pairing = feedback.pairing.load() || remote::TheHands(kind).sync.load() > 0;
    self.syncBtn.title = linked ? @"Connected" : pairing ? @"Pairing…" : @"Pair";
    self.syncBtn.enabled = !linked && !pairing && !self.ui->frontend->paused.load();
    self.syncBtn.toolTip = linked || pairing ? nil :
        self.ui->frontend->paused.load() ? @"Resume the console to pair" : @"Pair with the console in the Wii U Menu";
}

- (void)pressSync:(id)sender {
    if (self.activeType == EmulatedController::GamePad) {
        gamepad::PressSync();
        return;
    }
    [self updatePairingStatus];
    if (!self.syncBtn.enabled) return;
    // Both physical buttons. The console firmware still discovers and pairs the controller.
    remote::TheHands([self remoteKind]).sync.fetch_add(1);
    self.ui->frontend->consoleSync.fetch_add(1);
    [self updatePairingStatus];
}

- (void)resetDefaults:(id)sender {
    [self cancelCapture];
    self.ui->input.For(self.activeType) = ControllerConfig::Defaults(self.activeType);
    ApplySettings(*self.ui);
}

- (void)optionChanged:(id)sender {
    auto& cfg = [self currentConfig];
    if (self.activeType == EmulatedController::WiiRemote) {
        cfg.nunchuk = (self.nunchukBox.state == NSControlStateValueOn);
        cfg.mousePointer = (self.pointerBox.state == NSControlStateValueOn);
    }
    ApplySettings(*self.ui);
}

- (void)bindButtonClicked:(VirtualWiiUBindButton*)sender {
    const int idx = sender.controlIndex;
    if (self.capturingSlot == idx) { [self cancelCapture]; return; }
    [self cancelCapture];

    self.capturingSlot = idx;
    self.statusLabel.stringValue = [NSString stringWithFormat:@"Press a key for %@ or press Escape to cancel.",
                                    Str(ControlLabel(self.activeType, idx))];
    [self refreshButtonLabels];

    self.ui->window->SetCaptureActive(true);
}

- (BOOL)handleKeyDown:(NSEvent*)event {
    if (self.capturingSlot < 0) return NO;
    const uint16_t kc = event.keyCode;
    if (kc == 0x35) { // Escape
        [self cancelCapture];
        return YES;
    }
    const int sc = MacKeyCodeToScancode(kc);
    if (sc == 0) return YES;
    const int idx = self.capturingSlot;
    [self cancelCapture];
    auto& cfg = [self currentConfig];
    cfg.keys[size_t(idx)] = sc;
    ApplySettings(*self.ui);
    [self refreshButtonLabels];
    return YES;
}

- (void)clearSlot:(int)index {
    if (index < 0 || index >= ControlCount(self.activeType)) return;
    [self cancelCapture];
    auto& cfg = [self currentConfig];
    cfg.keys[size_t(index)] = 0;
    ApplySettings(*self.ui);
    [self refreshButtonLabels];
}

// ---- Profiles
- (void)profileSelected:(id)sender {
    [self cancelCapture];
    const NSInteger idx = self.profilePop.indexOfSelectedItem;
    if (idx <= 0) return;
    const std::string name = self.profilePop.titleOfSelectedItem.UTF8String;
    ControllerConfig loaded;
    if (LoadInputProfile(name, self.activeType, loaded)) {
        self.ui->input.For(self.activeType) = loaded;
        ApplySettings(*self.ui);
        [self refresh];
        [self.profilePop selectItemWithTitle:Str(name)];
    }
}

- (void)saveProfile:(id)sender {
    [self cancelCapture];
    NSAlert* a = [NSAlert new];
    a.messageText = @"Save Profile";

    [a addButtonWithTitle:@"Save"];
    [a addButtonWithTitle:@"Cancel"];
    NSTextField* tf = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 240, 24)];
    tf.placeholderString = @"Profile Name";
    a.accessoryView = tf;
    [a.window setInitialFirstResponder:tf];
    if ([a runModal] != NSAlertFirstButtonReturn) return;
    NSString* trimmed = [tf.stringValue stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    if (!trimmed.length) return;
    const std::string name = trimmed.UTF8String;
    SaveInputProfile(name, [self currentConfig]);
    [self rebuildProfiles];
    [self.profilePop selectItemWithTitle:Str(name)];
}

- (void)deleteProfile:(id)sender {
    [self cancelCapture];
    if (self.profilePop.indexOfSelectedItem <= 0) return;
    const std::string name = self.profilePop.titleOfSelectedItem.UTF8String;
    DeleteInputProfile(name, self.activeType);
    [self rebuildProfiles];
}

@end

namespace app::gui {

namespace {
VirtualWiiUInputController* g_inputWin = nil;
}

void ShowInputSettingsWindow(Ui& ui) {
    const auto initial = ui.input.active;
    @autoreleasepool {
        if (!g_inputWin) {
            g_inputWin = [VirtualWiiUInputController new];
            g_inputWin.ui = &ui;
            g_inputWin.activeType = initial;
            [g_inputWin build];
            [g_inputWin rebuildGrid];
        } else {
            g_inputWin.ui = &ui;
            if (g_inputWin.activeType != initial) {
                [g_inputWin cancelCapture];
                g_inputWin.activeType = initial;
                [g_inputWin rebuildGrid];
            }
        }
        [g_inputWin refresh];
        [g_inputWin.window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
    }
}

void UpdatePairingStatus() {
    if (g_inputWin.window.visible) [g_inputWin updatePairingStatus];
}

void RefreshInputSettingsWindow(Ui& ui) {
    @autoreleasepool {
        if (g_inputWin && g_inputWin.window.visible) {
            g_inputWin.ui = &ui;
            [g_inputWin refresh];
        }
    }
}

} // namespace app::gui
