#include "app/gui/gamepad_access.h"
#include "app/gui/design.h"
#import <AVFoundation/AVFoundation.h>

@interface VirtualWiiUAccessController : NSObject <NSWindowDelegate>
@property(strong) NSWindow* window;
@property(strong) NSArray<NSButton*>* actions;
@property(strong) NSArray<NSTextField*>* labels;
@property(strong) NSButton* done;
@property BOOL requesting;
@property BOOL camera;
@property BOOL microphone;
@end

@implementation VirtualWiiUAccessController

- (instancetype)init {
    if ((self = [super init])) {
        // Refresh after a visit to System Settings, even if this panel is closed.
        [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(refresh:)
            name:NSApplicationDidBecomeActiveNotification object:NSApp];
        [self refresh:nil];
    }
    return self;
}

- (void)build {
    auto form = [[VirtualWiiUForm alloc] initWithWidth:460];
    [form section:@"Built-in GamePad"];
    auto actions = [NSMutableArray<NSButton*> new];
    auto labels = [NSMutableArray<NSTextField*> new];
    for (NSString* name in @[@"Camera", @"Microphone"]) {
        auto status = [NSTextField labelWithString:@""];
        status.frame = NSMakeRect(0, 0, 105, 17);
        status.alignment = NSTextAlignmentRight;
        status.textColor = NSColor.secondaryLabelColor;
        auto button = [NSButton buttonWithTitle:@"Allow…" target:self action:@selector(change:)];
        button.frame = NSMakeRect(0, 0, 124, 26);
        button.tag = actions.count;
        [form row:name controls:@[status, button]];
        [actions addObject:button];
        [labels addObject:status];
    }
    self.actions = actions;
    self.labels = labels;
    [form footer:@"Use your Mac’s camera for features like scanning QR codes and its microphone for voice input. Both are optional and only used when the GamePad requests them.\n\nYou can change access later in GamePad → Camera & Microphone."];
    self.done = [NSButton buttonWithTitle:@"Continue" target:self action:@selector(close:)];
    self.done.controlSize = NSControlSizeLarge;
    self.done.keyEquivalent = @"\r";
    [form buttons:@[self.done]];
    [form relayout];
    self.window = [[NSWindow alloc] initWithContentRect:form.frame
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
        backing:NSBackingStoreBuffered defer:NO];
    self.window.title = @"Camera & Microphone";
    self.window.delegate = self;
    self.window.releasedWhenClosed = NO;
    [app::gui::Panel(self.window) addSubview:form];
    [self.window center];
}

- (void)refresh:(NSNotification*)notification {
    for (NSInteger i = 0; i < 2; ++i) {
        const auto status = [AVCaptureDevice authorizationStatusForMediaType:i ? AVMediaTypeAudio : AVMediaTypeVideo];
        const BOOL allowed = status == AVAuthorizationStatusAuthorized;
        if (i) self.microphone = allowed;
        else self.camera = allowed;
        if (!self.window) continue;
        auto button = self.actions[i];
        auto label = self.labels[i];
        const BOOL undecided = status == AVAuthorizationStatusNotDetermined;
        const BOOL restricted = status == AVAuthorizationStatusRestricted;
        label.stringValue = allowed ? @"Allowed" : restricted ? @"Restricted" : undecided ? @"Not Set" : @"Denied";
        button.title = undecided ? @"Allow…" : @"Settings…";
        button.accessibilityLabel = [NSString stringWithFormat:@"%@ %@, %@", undecided ? @"Allow" : @"Settings for",
                                     i ? @"Microphone" : @"Camera", label.stringValue];
        button.enabled = !self.requesting && !restricted;
    }
    self.done.enabled = !self.requesting;
}

- (void)change:(NSButton*)sender {
    if (self.requesting) return;
    AVMediaType type = sender.tag ? AVMediaTypeAudio : AVMediaTypeVideo;
    if ([AVCaptureDevice authorizationStatusForMediaType:type] != AVAuthorizationStatusNotDetermined) {
        NSString* url = sender.tag ? @"x-apple.systempreferences:com.apple.preference.security?Privacy_Microphone"
                                   : @"x-apple.systempreferences:com.apple.preference.security?Privacy_Camera";
        [NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:url]];
        return;
    }
    self.requesting = YES;
    [self refresh:nil];
    [AVCaptureDevice requestAccessForMediaType:type completionHandler:^(BOOL granted) {
        [self performSelectorOnMainThread:@selector(requestFinished:) withObject:nil waitUntilDone:NO];
    }];
}

- (void)requestFinished:(id)sender {
    self.requesting = NO;
    [self refresh:nil];
}

- (void)close:(id)sender { [self.window performClose:sender]; }
- (BOOL)windowShouldClose:(NSWindow*)sender { return !self.requesting; }
- (void)windowWillClose:(NSNotification*)note {
    if (NSApp.modalWindow == self.window) [NSApp stopModal];
}
@end

namespace app::gui {
namespace {
VirtualWiiUAccessController* Controller() {
    static auto controller = [VirtualWiiUAccessController new];
    return controller;
}
}

GamePadAccess CurrentGamePadAccess() {
    auto controller = Controller();
    return {bool(controller.camera), bool(controller.microphone)};
}

void ShowGamePadAccess(bool firstRun) {
    @autoreleasepool {
        auto controller = Controller();
        [controller refresh:nil];
        if (firstRun && controller.camera && controller.microphone) return;
        if (!controller.window) [controller build];
        controller.done.title = firstRun ? @"Continue" : @"Done";
        [controller refresh:nil];
        if (firstRun) [NSApp runModalForWindow:controller.window];
        else [controller.window makeKeyAndOrderFront:nil];
    }
}
} // namespace app::gui
