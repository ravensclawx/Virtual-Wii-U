#include "app/gui/design.h"
#include "app/install.h"
#import <Cocoa/Cocoa.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include "app/gui/downloader_window.h"
#include "app/frontend.h"
#include "app/settings.h"
#include "provision/keys.h"
#include "provision/manifests.h"
#include "provision/otp_seeprom.h"
#include "provision/provisioner.h"
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <thread>

using namespace app;

namespace {

NSString* Str(const std::string& s) { return [NSString stringWithUTF8String:s.c_str()] ?: @""; }

NSTextField* Label(NSString* text, NSRect r, BOOL secondary = NO, BOOL bold = NO) {
    NSTextField* l = [NSTextField wrappingLabelWithString:text];
    l.frame = r;
    if (bold) l.font = [NSFont boldSystemFontOfSize:NSFont.systemFontSize];
    else if (secondary) {
        l.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
        l.textColor = NSColor.secondaryLabelColor;
    }
    return l;
}

} // namespace

@interface VirtualWiiUDownloaderController : NSObject <NSWindowDelegate, NSTextFieldDelegate>
@property(assign) Ui* ui;
@property(assign) BOOL modalMode;
@property(assign) BOOL completed;
@property(copy) NSString* completedFolder;
@property(strong) NSWindow* window;
@property(strong) NSPopUpButton* regionPop;
@property(strong) NSPopUpButton* versionPop;
@property(copy) NSString* targetFolder;
@property(copy) NSString* otpPath;
@property(copy) NSString* seepromPath;
@property(strong) NSTextField* identityStatus;
@property(strong) NSButton* importIdentityBtn;
@property(strong) NSButton* clearIdentityBtn;
@property(strong) NSTextField* commonKeyField;
@property(strong) NSTextField* vwiiCommonKeyField;
@property(strong) NSTextField* starbuckKeyField;
@property(strong) NSTextField* espressoKeyField;
@property(strong) NSTextField* sslRsaKeyField;
@property(strong) NSProgressIndicator* progressBar;
@property(strong) NSTextField* stageLabel;
@property(strong) NSTextField* percentLabel;
@property(assign) CGFloat idleHeight;

@property(strong) NSButton* startBtn;
@property(strong) NSButton* cancelBtn;
@end

@implementation VirtualWiiUDownloaderController {
    std::shared_ptr<std::atomic<bool>> _running;
    std::shared_ptr<std::atomic<bool>> _cancel;
    std::thread _worker;
    std::vector<provision::FirmwareOption> _versions;
}

- (instancetype)init {
    if ((self = [super init])) {
        _running = std::make_shared<std::atomic<bool>>(false);
        _cancel = std::make_shared<std::atomic<bool>>(false);
        _targetFolder = Str(DefaultDataFolder());
        _otpPath = @"";
        _seepromPath = @"";
    }
    return self;
}

- (void)dealloc {
    if (_cancel) _cancel->store(true);
    if (_worker.joinable()) _worker.join();
}

- (void)build {
    const CGFloat W = 500, actionsHeight = 56;
    auto w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, W, 200)
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
        backing:NSBackingStoreBuffered defer:NO];
    w.title = self.modalMode ? @"Set Up Virtual Wii U" : @"Install System Software";
    if (self.modalMode) {
        w.titleVisibility = NSWindowTitleHidden;
        w.titlebarAppearsTransparent = YES;
    }
    w.releasedWhenClosed = NO;
    w.delegate = self;
    self.window = w;
    NSView* v = gui::Panel(w);
    auto form = [[VirtualWiiUForm alloc] initWithWidth:W];
    [form section:@"System Software"];
    self.regionPop = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(0, 0, 200, 26) pullsDown:NO];
    [self.regionPop addItemsWithTitles:@[@"North America", @"Europe", @"Japan"]];
    self.regionPop.target = self;
    self.regionPop.action = @selector(regionChanged:);
    [form row:@"Region" control:self.regionPop];
    self.versionPop = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(0, 0, 200, 26) pullsDown:NO];
    self.versionPop.target = self;
    self.versionPop.action = @selector(versionChanged:);
    [form row:@"Version" control:self.versionPop];
    [self refreshVersionsForRegion];

    [form section:@"Encryption Keys"];
    auto field = [&](NSString* name) {
        auto f = [[NSSecureTextField alloc] initWithFrame:NSMakeRect(0, 0, 290, 24)];
        f.placeholderString = @"32 hexadecimal digits";
        f.accessibilityLabel = name;
        f.font = [NSFont monospacedSystemFontOfSize:12 weight:NSFontWeightRegular];
        f.delegate = self;
        [form row:name control:f];
        return f;
    };
    self.commonKeyField = field(@"Wii U Common");
    self.vwiiCommonKeyField = field(@"vWii Common");
    self.starbuckKeyField = field(@"Starbuck Ancast");
    self.espressoKeyField = field(@"Espresso Ancast");

    [form section:@"Online Services"];
    self.sslRsaKeyField = field(@"SSL RSA");
    self.identityStatus = Label(@"", NSMakeRect(0, 0, 130, 19));
    self.importIdentityBtn = [NSButton buttonWithTitle:@"Import…" target:self action:@selector(importIdentity:)];
    self.importIdentityBtn.frame = NSMakeRect(0, 0, 94, 28);
    self.clearIdentityBtn = [NSButton buttonWithTitle:@"Clear" target:self action:@selector(clearIdentity:)];
    self.clearIdentityBtn.frame = NSMakeRect(0, 0, 72, 28);
    [form row:@"Console Identity" controls:@[self.identityStatus, self.clearIdentityBtn, self.importIdentityBtn]];
    [form footer:@"The SSL RSA key is required. Importing otp.bin and seeprom.bin from your Wii U is optional."];
    [form relayout];
    [form setFrameOrigin:NSMakePoint(0, actionsHeight)];
    const CGFloat top = NSMaxY(form.frame);
    [w setContentSize:NSMakeSize(W, top + (self.modalMode ? 80 : 0))];
    [v addSubview:form];
    if (self.modalMode) {
        auto icon = [NSImageView imageViewWithImage:NSApp.applicationIconImage];
        icon.frame = NSMakeRect(20, top, 68, 68);
        [v addSubview:icon];
        auto title = Label(@"Welcome to Virtual Wii U", NSMakeRect(100, top + 31, 380, 30));
        title.font = [NSFont systemFontOfSize:23 weight:NSFontWeightBold];
        [v addSubview:title];
        [v addSubview:Label(@"Download system software from Nintendo to get started.",
                            NSMakeRect(100, top + 9, 380, 20), YES)];
    }
    [self refreshIdentityLabel];

    // Keep the form and welcome header anchored above the expanding footer.
    self.idleHeight = NSHeight(v.bounds);
    for (NSView* view in v.subviews) view.autoresizingMask = NSViewMinYMargin;

    self.cancelBtn = [NSButton buttonWithTitle:@"Cancel" target:self action:@selector(cancelOrClose:)];
    self.cancelBtn.keyEquivalent = @"\e";
    self.startBtn = [NSButton buttonWithTitle:@"Download & Install" target:self action:@selector(startDownload:)];
    self.startBtn.keyEquivalent = @"\r";
    self.startBtn.bezelColor = NSColor.controlAccentColor;

    CGFloat right = W - 20;
    for (NSButton* button in @[self.startBtn, self.cancelBtn]) {
        button.controlSize = NSControlSizeLarge;
        gui::Action(button);
        [button sizeToFit];
        const CGFloat width = std::max<CGFloat>(96, NSWidth(button.frame) + 8);
        button.frame = NSMakeRect(right - width, 14, width, 34);
        [v addSubview:button];
        right -= width + 8;
    }
    self.stageLabel = Label(@"", NSMakeRect(24, 21, right - 32, 20));
    [v addSubview:self.stageLabel];
    self.percentLabel = Label(@"", NSMakeRect(W - 88, 80, 64, 20));
    self.percentLabel.alignment = NSTextAlignmentRight;
    self.percentLabel.font = [NSFont monospacedDigitSystemFontOfSize:13 weight:NSFontWeightRegular];
    self.percentLabel.hidden = YES;
    [v addSubview:self.percentLabel];
    self.progressBar = [[NSProgressIndicator alloc] initWithFrame:NSMakeRect(24, 60, W - 48, 16)];
    self.progressBar.controlSize = NSControlSizeSmall;
    self.progressBar.indeterminate = NO;
    self.progressBar.maxValue = 1;
    self.progressBar.hidden = YES;
    [v addSubview:self.progressBar];
    [self loadSavedFields];
    [w center];
}

- (void)loadSavedFields {
    NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
    if ([d objectForKey:@"ProvisionRegion"]) {
        const NSInteger r = std::clamp<NSInteger>([d integerForKey:@"ProvisionRegion"], 0, 2);
        [self.regionPop selectItemAtIndex:r];
        [self refreshVersionsForRegion];
    }
    if (NSString* ver = [d stringForKey:@"ProvisionVersionId"]; ver.length) {
        const std::string want = ver.UTF8String;
        for (size_t i = 0; i < _versions.size(); i++) {
            if (_versions[i].id == want) {
                [self.versionPop selectItemAtIndex:NSInteger(i)];
                break;
            }
        }
    }
    auto restore = [&](NSTextField* f, NSString* key) {
        if (NSString* val = [d stringForKey:key]; val.length) f.stringValue = val;
    };
    restore(self.commonKeyField, @"ProvisionKeyCommon");
    restore(self.vwiiCommonKeyField, @"ProvisionKeyVwiiCommon");
    restore(self.starbuckKeyField, @"ProvisionKeyStarbuck");
    restore(self.espressoKeyField, @"ProvisionKeyEspresso");
    restore(self.sslRsaKeyField, @"ProvisionKeySslRsa");

    std::error_code ec;
    if (NSString* otp = [d stringForKey:@"ProvisionOtpPath"]; otp.length && std::filesystem::exists(otp.UTF8String, ec)) {
        self.otpPath = otp;
    }
    if (NSString* seep = [d stringForKey:@"ProvisionSeepromPath"]; seep.length && std::filesystem::exists(seep.UTF8String, ec)) {
        self.seepromPath = seep;
        provision::Region r = provision::Region::USA;
        if (provision::DetectSeepromRegion(seep.UTF8String, r)) {
            [self.regionPop selectItemAtIndex:NSInteger(r)];
            [self refreshVersionsForRegion];
            if (NSString* ver = [d stringForKey:@"ProvisionVersionId"]; ver.length) {
                const std::string want = ver.UTF8String;
                for (size_t i = 0; i < _versions.size(); i++) {
                    if (_versions[i].id == want) {
                        [self.versionPop selectItemAtIndex:NSInteger(i)];
                        break;
                    }
                }
            }
        }
    }
    [self refreshIdentityLabel];
}

- (void)saveFields {
    NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
    [d setInteger:self.regionPop.indexOfSelectedItem forKey:@"ProvisionRegion"];
    const NSInteger vIdx = self.versionPop.indexOfSelectedItem;
    if (vIdx >= 0 && size_t(vIdx) < _versions.size()) {
        [d setObject:Str(_versions[size_t(vIdx)].id) forKey:@"ProvisionVersionId"];
    }
    auto store = [&](NSString* val, NSString* key) {
        if (val.length) [d setObject:val forKey:key];
        else [d removeObjectForKey:key];
    };
    store(self.commonKeyField.stringValue, @"ProvisionKeyCommon");
    store(self.vwiiCommonKeyField.stringValue, @"ProvisionKeyVwiiCommon");
    store(self.starbuckKeyField.stringValue, @"ProvisionKeyStarbuck");
    store(self.espressoKeyField.stringValue, @"ProvisionKeyEspresso");
    store(self.sslRsaKeyField.stringValue, @"ProvisionKeySslRsa");
    store(self.otpPath, @"ProvisionOtpPath");
    store(self.seepromPath, @"ProvisionSeepromPath");
}

- (void)controlTextDidChange:(NSNotification*)obj {
    [self saveFields];
}

- (void)controlTextDidEndEditing:(NSNotification*)obj {
    [self saveFields];
}

- (void)refreshVersionsForRegion {
    std::string prevId;
    const NSInteger prevIdx = self.versionPop.indexOfSelectedItem;
    if (prevIdx > 0 && size_t(prevIdx) < _versions.size()) prevId = _versions[size_t(prevIdx)].id;

    const auto region = provision::Region(self.regionPop.indexOfSelectedItem);
    _versions = provision::AvailableFirmwareVersions(region);
    [self.versionPop removeAllItems];
    NSInteger selectIdx = 0;
    for (size_t i = 0; i < _versions.size(); i++) {
        [self.versionPop addItemWithTitle:i ? Str(_versions[i].id) : [@"Latest · " stringByAppendingString:Str(_versions[i].id)]];
        if (!prevId.empty() && _versions[i].id == prevId) selectIdx = NSInteger(i);
    }
    if (self.versionPop.numberOfItems > 0) [self.versionPop selectItemAtIndex:selectIdx];
}

- (void)regionChanged:(id)sender {
    [self refreshVersionsForRegion];
    [self refreshIdentityLabel];
    [self saveFields];
}

- (void)versionChanged:(id)sender {
    [self saveFields];
}

- (void)refreshIdentityLabel {
    const BOOL haveOtp = self.otpPath.length > 0;
    const BOOL haveSeep = self.seepromPath.length > 0;
    self.regionPop.enabled = !_running->load() && !haveSeep;
    self.clearIdentityBtn.enabled = !_running->load() && (haveOtp || haveSeep);
    if (haveOtp && haveSeep) {
        self.identityStatus.stringValue = @"Imported";
        self.identityStatus.textColor = NSColor.labelColor;
    } else if (haveOtp) {
        self.identityStatus.stringValue = @"Choose seeprom.bin";
        self.identityStatus.textColor = NSColor.systemOrangeColor;
    } else if (haveSeep) {
        self.identityStatus.stringValue = @"Choose otp.bin";
        self.identityStatus.textColor = NSColor.systemOrangeColor;
    } else {
        self.identityStatus.stringValue = @"New Console";
        self.identityStatus.textColor = NSColor.secondaryLabelColor;
    }
}

- (void)setInputsEnabled:(BOOL)en {
    self.regionPop.enabled = en && !self.seepromPath.length;
    self.versionPop.enabled = en;
    self.importIdentityBtn.enabled = en;
    self.clearIdentityBtn.enabled = en && (self.otpPath.length > 0 || self.seepromPath.length > 0);
    self.commonKeyField.enabled = en;
    self.vwiiCommonKeyField.enabled = en;
    self.starbuckKeyField.enabled = en;
    self.espressoKeyField.enabled = en;
    self.sslRsaKeyField.enabled = en;
    self.startBtn.enabled = en;
    self.startBtn.hidden = !en;
    self.cancelBtn.enabled = YES;
    self.progressBar.hidden = self.percentLabel.hidden = en;
    const CGFloat right = en ? NSMinX(self.startBtn.frame) - 8 : NSMaxX(self.startBtn.frame);
    const CGFloat cancelX = right - NSWidth(self.cancelBtn.frame);
    [self.cancelBtn setFrameOrigin:NSMakePoint(cancelX, NSMinY(self.startBtn.frame))];
    self.stageLabel.frame = en ? NSMakeRect(24, 21, cancelX - 40, 20)
                               : NSMakeRect(24, 80, NSMinX(self.percentLabel.frame) - 32, 20);
    gui::ResizeKeepingTop(self.window, self.idleHeight + (en ? 0 : 48), NO);
}

- (void)updateProgress:(double)fraction {
    if (_cancel->load()) return;
    self.progressBar.doubleValue = fraction;
    self.percentLabel.stringValue = [NSString stringWithFormat:@"%.0f%%", fraction * 100];
    self.stageLabel.stringValue = fraction < 0.06 ? @"Preparing Download" :
                                  fraction < 0.87 ? @"Downloading System Software" :
                                                    @"Installing System Software";
    self.progressBar.accessibilityLabel = self.stageLabel.stringValue;
}

- (void)applyIdentityFiles:(NSArray<NSURL*>*)urls {
    for (NSURL* u in urls) {
        const std::string p = u.path.UTF8String;
        std::ifstream f(p, std::ios::binary | std::ios::ate);
        if (!f) continue;
        const auto sz = f.tellg();
        f.seekg(0);
        if (sz == 0x400) {
            uint8_t otp[0x400]{};
            f.read(reinterpret_cast<char*>(otp), 0x400);
            self.otpPath = u.path;
            std::array<uint8_t, 16> k{};
            if (!self.starbuckKeyField.stringValue.length) {
                std::memcpy(k.data(), &otp[0x090], 16);
                self.starbuckKeyField.stringValue = Str(provision::ToHex16(k));
            }
            if (!self.commonKeyField.stringValue.length) {
                std::memcpy(k.data(), &otp[0x0E0], 16);
                self.commonKeyField.stringValue = Str(provision::ToHex16(k));
            }
            if (!self.vwiiCommonKeyField.stringValue.length) {
                std::memcpy(k.data(), &otp[0x0D0], 16);
                self.vwiiCommonKeyField.stringValue = Str(provision::ToHex16(k));
            }
            if (!self.sslRsaKeyField.stringValue.length) {
                std::memcpy(k.data(), &otp[0x120], 16);
                self.sslRsaKeyField.stringValue = Str(provision::ToHex16(k));
            }
        } else if (sz == 0x200) {
            self.seepromPath = u.path;
            provision::Region r = provision::Region::USA;
            if (provision::DetectSeepromRegion(p, r)) {
                [self.regionPop selectItemAtIndex:NSInteger(r)];
                [self refreshVersionsForRegion];
            }
        } else {
            ShowAlert("Unrecognized file", "Choose otp.bin (1024 bytes) and/or seeprom.bin (512 bytes).");
        }
    }
    // Auto-pair sibling file in the same folder when only one was selected
    std::error_code ec;
    if (self.otpPath.length && !self.seepromPath.length) {
        const auto sib = std::filesystem::path(self.otpPath.UTF8String).parent_path() / "seeprom.bin";
        if (std::filesystem::exists(sib, ec) && std::filesystem::file_size(sib, ec) == 0x200) {
            self.seepromPath = Str(sib.string());
            provision::Region r = provision::Region::USA;
            if (provision::DetectSeepromRegion(sib.string(), r)) {
                [self.regionPop selectItemAtIndex:NSInteger(r)];
                [self refreshVersionsForRegion];
            }
        }
    } else if (self.seepromPath.length && !self.otpPath.length) {
        const auto sib = std::filesystem::path(self.seepromPath.UTF8String).parent_path() / "otp.bin";
        if (std::filesystem::exists(sib, ec) && std::filesystem::file_size(sib, ec) == 0x400) {
            [self applyIdentityFiles:@[ [NSURL fileURLWithPath:Str(sib.string())] ]];
            return;
        }
    }
    [self refreshIdentityLabel];
    [self saveFields];
}

- (void)importIdentity:(id)sender {
    NSOpenPanel* p = [NSOpenPanel openPanel];
    p.allowsMultipleSelection = YES;
    p.message = @"Choose otp.bin and seeprom.bin from your Wii U for Nintendo Network ID and Nintendo eShop.";
    p.allowedContentTypes = @[ UTTypeData ];
    if ([p runModal] == NSModalResponseOK && p.URLs.count) [self applyIdentityFiles:p.URLs];
}

- (void)clearIdentity:(id)sender {
    self.otpPath = @"";
    self.seepromPath = @"";
    [self refreshIdentityLabel];
    [self saveFields];
}

- (void)startDownload:(id)sender {
    if (_running->load()) return;
    [self saveFields];

    provision::ProvisionOptions opts;
    opts.region = provision::Region(self.regionPop.indexOfSelectedItem);
    const NSInteger vIdx = self.versionPop.indexOfSelectedItem;
    opts.versionId = (vIdx >= 0 && size_t(vIdx) < _versions.size()) ? _versions[size_t(vIdx)].id : "latest";
    opts.outputRoot = self.targetFolder.length ? self.targetFolder.UTF8String : DefaultDataFolder();
    opts.systemSubdir = "system.staging";
    opts.otpPath = self.otpPath.UTF8String;
    opts.seepromPath = self.seepromPath.UTF8String;
    if (opts.outputRoot.empty()) {
        ShowAlert("Missing install location", "Could not resolve ~/Library/Application Support/Virtual Wii U.");
        return;
    }
    if (opts.otpPath.empty() != opts.seepromPath.empty()) {
        ShowAlert("Incomplete online identity", "Choose otp.bin and seeprom.bin or click Clear.");
        return;
    }
    opts.keys.hasCommon = provision::ParseHex16(self.commonKeyField.stringValue.UTF8String, opts.keys.commonKey);
    opts.keys.hasVwiiCommon = provision::ParseHex16(self.vwiiCommonKeyField.stringValue.UTF8String, opts.keys.vwiiCommonKey);
    opts.keys.hasStarbuck = provision::ParseHex16(self.starbuckKeyField.stringValue.UTF8String, opts.keys.starbuckAncastKey);
    opts.keys.hasEspresso = provision::ParseHex16(self.espressoKeyField.stringValue.UTF8String, opts.keys.espressoAncastKey);
    opts.keys.hasSslRsa = provision::ParseHex16(self.sslRsaKeyField.stringValue.UTF8String, opts.keys.sslRsaKey);
    if (!opts.keys.Complete()) {
        ShowAlert("Invalid keys", "Enter 32 hexadecimal digits for each key.");
        return;
    }

    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::path(opts.outputRoot) / opts.systemSubdir, ec);
    if (ec) { ShowAlert("Couldn’t prepare the download", ec.message()); return; }
    if (_worker.joinable()) _worker.join();
    _cancel->store(false);
    _running->store(true);
    self.completed = NO;
    [self setInputsEnabled:NO];
    [self updateProgress:0];

    __weak VirtualWiiUDownloaderController* weakSelf = self;
    auto cancelFlag = _cancel;
    auto runningFlag = _running;
    _worker = std::thread([weakSelf, opts, cancelFlag, runningFlag]() { @autoreleasepool {
        std::string err;
        const bool ok = provision::ProvisionFromNus(opts, err, cancelFlag.get(), [weakSelf](const provision::Progress& p) {
            const double frac = p.fraction;
            dispatch_async(dispatch_get_main_queue(), ^{
                [weakSelf updateProgress:frac];
            });
        });

        NSString* errStr = Str(err);
        NSString* outFolder = Str(opts.outputRoot);
        dispatch_async(dispatch_get_main_queue(), ^{
            VirtualWiiUDownloaderController* s = weakSelf;
            if (!s) return;
            runningFlag->store(false);
            const bool wasCancelled = cancelFlag->load();
            if (ok && !wasCancelled) {
                s.completed = YES;
                s.completedFolder = outFolder;
                [s updateProgress:1];
                s.cancelBtn.enabled = NO;
                if (s.modalMode) {
                    if (auto ec = InstallSystem(outFolder.UTF8String)) {
                        s.completed = NO;
                        s.stageLabel.stringValue = @"Installation Failed";
                        [s setInputsEnabled:YES];
                        ShowAlert("Couldn’t install system software", ec.message());
                        return;
                    }
                    [NSApp stopModalWithCode:NSModalResponseOK];
                    [s.window close];
                } else if (s.ui) {

                    NSAlert* a = [NSAlert new];
                    a.messageText = @"System software ready";
                    a.informativeText = @"Restart to use the new system. Your current system and saves will stay in the Previous System folder.";
                    [a addButtonWithTitle:@"Restart Now"];
                    [a addButtonWithTitle:@"Cancel"];
                    if ([a runModal] == NSAlertFirstButtonReturn) {
                        s.ui->applyStagedSystem = true;
                        s.ui->restart = true;
                        s.ui->frontend->quit.store(true);
                    }
                    if (!s.ui->applyStagedSystem) {
                        std::error_code ec;
                        std::filesystem::remove_all(std::filesystem::path(outFolder.UTF8String) / "system.staging", ec);
                    }
                    [s.window close];
                }
            } else {
                std::error_code ec;
                std::filesystem::remove_all(std::filesystem::path(outFolder.UTF8String) / "system.staging", ec);
                s.stageLabel.stringValue = wasCancelled ? @"Cancelled" : @"Download Failed";
                [s setInputsEnabled:YES];

                if (!wasCancelled) ShowAlert("Download failed", errStr.UTF8String);
            }
        });
    }});
}

- (void)windowWillClose:(NSNotification*)notification {
    [self saveFields];
}

- (void)cancelOrClose:(id)sender {
    if (_running->load()) {
        _cancel->store(true);
        self.stageLabel.stringValue = @"Cancelling…";
        self.cancelBtn.enabled = NO;
        return;
    }
    if (self.modalMode) [NSApp stopModalWithCode:NSModalResponseCancel];
    [self.window close];
}

- (BOOL)windowShouldClose:(NSWindow*)sender {
    if (_running->load()) {
        [self cancelOrClose:sender];
        return NO;
    }
    if (self.modalMode) [NSApp stopModalWithCode:NSModalResponseCancel];
    return YES;
}

@end

namespace app::gui {

namespace {
VirtualWiiUDownloaderController* g_dl = nil;
}

void ShowDownloaderWindow(Ui& ui) {
    @autoreleasepool {
        if (!g_dl.window.visible) {
            g_dl = [VirtualWiiUDownloaderController new];
            [g_dl build];
        }
        g_dl.ui = &ui;
        g_dl.modalMode = NO;
        if (!ui.dataFolder.empty()) g_dl.targetFolder = Str(ui.dataFolder);
        [g_dl.window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
    }
}

bool RunDownloaderModal(std::string& outFolder) {
    @autoreleasepool {
        VirtualWiiUDownloaderController* ctrl = [VirtualWiiUDownloaderController new];
        ctrl.modalMode = YES;
        [ctrl build];
        if (!outFolder.empty()) ctrl.targetFolder = Str(outFolder);
        [NSApp activateIgnoringOtherApps:YES];
        const NSModalResponse r = [NSApp runModalForWindow:ctrl.window];
        if (r == NSModalResponseOK && ctrl.completed && ctrl.completedFolder.length) {
            outFolder = ctrl.completedFolder.UTF8String;
            return true;
        }
        return false;
    }
}

} // namespace app::gui
