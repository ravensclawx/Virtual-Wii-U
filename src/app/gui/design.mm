#include "app/gui/design.h"
#import <QuartzCore/QuartzCore.h>
#include <algorithm>
#include <cmath>

namespace {

constexpr CGFloat kSide = 20, kTop = 18, kInset = 14, kRow = 40, kRadius = 12;

NSColor* GroupFill() {
    return [NSColor colorWithName:nil dynamicProvider:^NSColor*(NSAppearance* a) {
        const BOOL dark = [[a bestMatchFromAppearancesWithNames:@[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]]
            isEqualToString:NSAppearanceNameDarkAqua];
        return dark ? [NSColor colorWithWhite:1 alpha:0.045] : [NSColor colorWithWhite:1 alpha:0.72];
    }];
}

NSColor* GroupEdge() {
    return [NSColor colorWithName:nil dynamicProvider:^NSColor*(NSAppearance* a) {
        const BOOL dark = [[a bestMatchFromAppearancesWithNames:@[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]]
            isEqualToString:NSAppearanceNameDarkAqua];
        return dark ? [NSColor colorWithWhite:1 alpha:0.07] : [NSColor colorWithWhite:0 alpha:0.06];
    }];
}

NSSize Fitting(NSView* v) {
    NSSize s = v.frame.size;
    if (s.width < 1 || s.height < 1) s = v.fittingSize;
    if ([v isKindOfClass:NSPopUpButton.class] && s.width < 180) s.width = 180;
    return s;
}

} // namespace

@implementation VirtualWiiUGroupBox
- (instancetype)initWithFrame:(NSRect)frame {
    if ((self = [super initWithFrame:frame])) {
        self.wantsLayer = YES;
        self.layer.cornerRadius = kRadius;
        self.layer.cornerCurve = kCACornerCurveContinuous;
        self.layer.borderWidth = 1;
    }
    return self;
}
- (void)viewDidChangeEffectiveAppearance {
    [super viewDidChangeEffectiveAppearance];
    self.needsDisplay = YES; // The layer holds resolved CGColors.
}
- (BOOL)wantsUpdateLayer { return YES; }
- (void)updateLayer {
    [self.effectiveAppearance performAsCurrentDrawingAppearance:^{
        self.layer.backgroundColor = GroupFill().CGColor;
        self.layer.borderColor = GroupEdge().CGColor;
    }];
}
@end

@interface VirtualWiiUFormSection : NSObject
@property(strong) NSTextField* header;
@property(strong) NSTextField* footer;
@property(strong) VirtualWiiUGroupBox* box;
@property(strong) NSMutableArray<NSView*>* rows;
@property(strong) NSMutableArray<NSBox*>* lines;
@end
@implementation VirtualWiiUFormSection
@end

@implementation VirtualWiiUForm {
    CGFloat _width;
    NSMutableArray<VirtualWiiUFormSection*>* _sections;
    NSArray<NSButton*>* _buttons;
}

- (instancetype)initWithWidth:(CGFloat)width {
    if ((self = [super initWithFrame:NSMakeRect(0, 0, width, 100)])) {
        _width = width;
        _sections = [NSMutableArray new];
    }
    return self;
}

- (BOOL)isFlipped { return YES; }

- (void)section:(NSString*)header {
    auto s = [VirtualWiiUFormSection new];
    s.rows = [NSMutableArray new];
    s.lines = [NSMutableArray new];
    if (header) {
        s.header = [NSTextField labelWithString:header];
        s.header.font = [NSFont systemFontOfSize:13 weight:NSFontWeightSemibold];
        [self addSubview:s.header];
    }
    s.box = [[VirtualWiiUGroupBox alloc] initWithFrame:NSMakeRect(kSide, 0, _width - 2 * kSide, kRow)];
    [self addSubview:s.box];
    [_sections addObject:s];
}

- (void)footer:(NSString*)text {
    auto s = _sections.lastObject;
    s.footer = [NSTextField wrappingLabelWithString:text];
    s.footer.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
    s.footer.textColor = NSColor.secondaryLabelColor;
    [self addSubview:s.footer];
}

- (NSView*)row:(NSString*)title control:(NSView*)control {
    return [self row:title controls:control ? @[control] : @[]];
}

- (NSView*)row:(NSString*)title controls:(NSArray<NSView*>*)controls {
    if (!_sections.count) [self section:nil];
    auto s = _sections.lastObject;
    const CGFloat w = _width - 2 * kSide;
    auto row = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, w, kRow)];
    CGFloat right = w - kInset;
    for (NSView* c in controls.reverseObjectEnumerator) {
        if ([c isKindOfClass:NSSwitch.class]) ((NSSwitch*)c).controlSize = NSControlSizeSmall;
        const NSSize size = Fitting(c);
        c.frame = NSMakeRect(right - size.width, std::round((kRow - size.height) / 2), size.width, size.height);
        c.autoresizingMask = NSViewMinXMargin;
        [row addSubview:c];
        right -= size.width + 8;
        if (title && !c.accessibilityLabel.length) c.accessibilityLabel = title;
    }
    if (title) {
        auto label = [NSTextField labelWithString:title];
        label.lineBreakMode = NSLineBreakByTruncatingTail;
        label.frame = NSMakeRect(kInset, std::round((kRow - 17) / 2), std::max<CGFloat>(40, right - kInset), 17);
        [row addSubview:label];
    }
    [s.box addSubview:row];
    [s.rows addObject:row];
    return row;
}

- (void)buttons:(NSArray<NSButton*>*)buttons {
    _buttons = buttons;
    for (NSButton* b in buttons) [self addSubview:b];
}

- (void)relayout {
    const CGFloat w = _width - 2 * kSide;
    CGFloat y = kTop;
    for (VirtualWiiUFormSection* s in _sections) {
        if (s.header) {
            s.header.frame = NSMakeRect(kSide + 6, y, w - 12, 17);
            y += 23;
        }
        NSMutableArray<NSView*>* shown = [NSMutableArray new];
        for (NSView* r in s.rows) if (!r.hidden) [shown addObject:r];
        const CGFloat h = std::max<CGFloat>(kRow * shown.count, 1);
        s.box.frame = NSMakeRect(kSide, y, w, h);
        while (s.lines.count < s.rows.count) {
            auto line = [[NSBox alloc] initWithFrame:NSZeroRect];
            line.boxType = NSBoxSeparator;
            [s.box addSubview:line];
            [s.lines addObject:line];
        }
        for (NSUInteger i = 0; i < shown.count; ++i) {
            shown[i].frame = NSMakeRect(0, h - kRow * (i + 1), w, kRow);
        }
        for (NSUInteger i = 0; i < s.lines.count; ++i) {
            s.lines[i].hidden = i + 1 >= shown.count;
            s.lines[i].frame = NSMakeRect(kInset, h - kRow * (i + 1), w - 2 * kInset, 1);
        }
        y += h;
        if (s.footer) {
            const NSSize size = [s.footer.cell cellSizeForBounds:NSMakeRect(0, 0, w - 12, 1000)];
            s.footer.frame = NSMakeRect(kSide + 6, y + 6, w - 12, std::ceil(size.height));
            y += 6 + std::ceil(size.height);
        }
        y += 20;
    }
    if (_buttons.count) {
        CGFloat right = _width - kSide;
        for (NSButton* b in _buttons.reverseObjectEnumerator) {
            [b sizeToFit];
            const CGFloat bw = std::max<CGFloat>(NSWidth(b.frame) + 8, 92);
            b.frame = NSMakeRect(right - bw, y, bw, NSHeight(b.frame));
            right -= bw + 10;
        }
        y += NSHeight(_buttons.firstObject.frame) + 20;
    } else {
        y += kTop - 20;
    }
    [self setFrameSize:NSMakeSize(_width, y)];
}
@end

namespace app::gui {

NSView* Panel(NSWindow* window) {
    window.titlebarSeparatorStyle = NSTitlebarSeparatorStyleNone;
    return window.contentView;
}

NSView* Group(NSView* parent, NSRect frame) {
    auto box = [[VirtualWiiUGroupBox alloc] initWithFrame:frame];
    [parent addSubview:box];
    return box;
}

void ResizeKeepingTop(NSWindow* window, CGFloat contentHeight, BOOL animate) {
    NSRect content = [window contentRectForFrameRect:window.frame];
    content.size.height = contentHeight;
    NSRect frame = [window frameRectForContentRect:content];
    frame.origin.y = NSMaxY(window.frame) - NSHeight(frame);
    if (NSEqualRects(frame, window.frame)) return;
    if (!animate || !window.visible || NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion) {
        [window setFrame:frame display:YES];
        return;
    }
    [NSAnimationContext runAnimationGroup:^(NSAnimationContext* context) {
        context.duration = 0.32;
        context.timingFunction = [CAMediaTimingFunction functionWithControlPoints:0.2 :0.9 :0.25 :1];
        context.allowsImplicitAnimation = YES;
        [window.animator setFrame:frame display:YES];
    }];
}

NSImage* GamePadGlyph(BOOL filled, NSString* label) {
    NSImage* image = [NSImage imageWithSize:NSMakeSize(26, 16) flipped:YES drawingHandler:^BOOL(NSRect rect) {
        NSBezierPath* body = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(0.5, 1, 25, 14)
                                                          xRadius:4.5 yRadius:4.5];
        [NSColor.blackColor set];
        [body fill];
        [NSGraphicsContext saveGraphicsState];
        NSGraphicsContext.currentContext.compositingOperation = NSCompositingOperationClear;
        NSRect screen = NSMakeRect(6.5, 4, 13, 7.5);
        NSRect cutout = filled ? screen : NSMakeRect(1.8, 2.3, 22.4, 11.4);
        CGFloat radius = filled ? 0.8 : 3.2;
        [[NSBezierPath bezierPathWithRoundedRect:cutout xRadius:radius yRadius:radius] fill];
        if (!filled) {
            [NSGraphicsContext restoreGraphicsState];
            auto bezel = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(screen, 0.55, 0.2)
                                                        xRadius:1 yRadius:1];
            bezel.lineWidth = 1;
            [bezel stroke];
        }
        auto dot = [](CGFloat x, CGFloat y, CGFloat r) {
            [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(x-r, y-r, 2*r, 2*r)] fill];
        };
        dot(3.7, 5.3, 1.4);
        dot(22.3, 5.3, 1.4);
        if (filled) dot(13, 13.1, 0.65);
        NSRectFillUsingOperation(NSMakeRect(2.45, 9.5, 3.2, 1), filled ? NSCompositingOperationClear : NSCompositingOperationSourceOver);
        NSRectFillUsingOperation(NSMakeRect(3.55, 8.4, 1, 3.2), filled ? NSCompositingOperationClear : NSCompositingOperationSourceOver);
        dot(21.95, 8.7, 0.7);
        dot(21.95, 11.3, 0.7);
        dot(20.65, 10, 0.7);
        dot(23.25, 10, 0.7);
        if (filled) [NSGraphicsContext restoreGraphicsState];
        return YES;
    }];
    [image setTemplate:YES];
    image.accessibilityDescription = label;
    return image;
}

} // namespace app::gui
