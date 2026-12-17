// Shared look of the app's panels, after macOS 26's own apps: Liquid Glass belongs to the navigation layer
// (toolbars and their controls); content sits in grouped, rounded sections on the window's background.
#pragma once
#import <Cocoa/Cocoa.h>

// A rounded section of a grouped form. Its subviews use bottom-up coordinates, like any NSView.
@interface VirtualWiiUGroupBox : NSView
@end

// A grouped form laid out from the top: sections with an optional header and footer, each holding rows of
// "title ... control". Hidden rows take no space; call -relayout after hiding or showing one.
@interface VirtualWiiUForm : NSView
- (instancetype)initWithWidth:(CGFloat)width;
- (void)section:(NSString*)header;
- (void)footer:(NSString*)text;
- (NSView*)row:(NSString*)title control:(NSView*)control;   // the row, for hiding
- (NSView*)row:(NSString*)title controls:(NSArray<NSView*>*)controls;
- (void)buttons:(NSArray<NSButton*>*)buttons;                 // a trailing row of buttons below the sections
- (void)relayout;                                             // sizes the form to its visible rows
@end

namespace app::gui {
// Prepares a panel window and returns the view to fill. The window's content size is kept.
NSView* Panel(NSWindow* window);

// A grouped section at `frame` in `parent`; returns the view to put its rows in.
NSView* Group(NSView* parent, NSRect frame);

inline void Action(NSButton* button) {
    button.bezelStyle = NSBezelStylePush;
}

inline void Heading(NSView* parent, NSString* title, CGFloat x, CGFloat y, CGFloat width) {
    auto label = [NSTextField labelWithString:title];
    label.font = [NSFont systemFontOfSize:13 weight:NSFontWeightSemibold];
    label.frame = NSMakeRect(x, y, width, 19);
    [parent addSubview:label];
}

// The Wii U GamePad as a template image: outline for screen choices, filled for controller settings.
NSImage* GamePadGlyph(BOOL filled, NSString* label);

// Animates `window` to a new content height, keeping its top edge where it is.
void ResizeKeepingTop(NSWindow* window, CGFloat contentHeight, BOOL animate);
}
