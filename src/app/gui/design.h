// The look of the settings windows, carried over from the macOS version (gui/design.mm at macos-final): forms of
// sections, each a header, a rounded group of 40-point rows (a title on the left, controls on the right) with
// lines between them, and an optional footnote; switches; and the toolbar's symbols, drawn here so they are the
// same on every system.
#pragma once
#include <QAbstractButton>
#include <QColor>
#include <QFrame>
#include <QIcon>
#include <QScrollArea>
#include <QString>
#include <QWidget>
#include <initializer_list>

class QLabel;
class QVBoxLayout;

namespace app::gui {

// The stage behind the screens (and the main window's toolbar): app/window.cpp's kStage.
QColor StageColour();
bool DarkPalette(const QPalette& p);

// A rounded group box (fill and edge from the palette, as the Mac's VirtualWiiUGroupBox).
class Group : public QFrame {
public:
    explicit Group(QWidget* parent = nullptr);
protected:
    void paintEvent(QPaintEvent*) override;
};

// Keep the actions outside the scrolling content on small displays.
QScrollArea* ScrollBody(QWidget* content);
void FitDialog(QWidget* dialog);
QFont ScaledFont(QFont font, double scale);

// Sections of rows. Add sections, rows and footers in order; the form sizes itself.
class Form : public QWidget {
public:
    explicit Form(int width, QWidget* parent = nullptr);
    QSize sizeHint() const override;
    void Section(const QString& header);           // empty: a section without a header
    QWidget* Row(const QString& title, std::initializer_list<QWidget*> controls);
    QWidget* Row(const QString& title, QWidget* control) { return Row(title, {control}); }
    QLabel* Footer(const QString& text);
    // Buttons under the last section, right-aligned (the first is the leftmost).
    void Buttons(std::initializer_list<QAbstractButton*> buttons);
private:
    QVBoxLayout* layout_;
    QVBoxLayout* rows_ = nullptr;   // the current section's
    int preferredWidth_;
};

// An on/off switch (the Mac's NSSwitch): a checkable button drawn as a pill.
class Switch : public QAbstractButton {
public:
    explicit Switch(QWidget* parent = nullptr);
    QSize sizeHint() const override { return {34, 20}; }
protected:
    void paintEvent(QPaintEvent*) override;
};

// A label in the secondary colour, smaller: hints and footnotes.
QLabel* Hint(const QString& text, QWidget* parent = nullptr);
// A section heading as in the forms (semibold), for layouts made by hand.
QLabel* Heading(const QString& text, QWidget* parent = nullptr);

enum class Glyph {
    Disc, Power, BothScreens, Tv, GamePad, Controller, Speaker, Wifi, Antenna, More,
};
// The symbol in `colour` (at 1x and 2x).
QIcon GlyphIcon(Glyph glyph, const QColor& colour, int size = 20);

// Matches the Windows 10/11 title bar to dark mode (always dark when `forceDark` is true, else follows palette).
void ApplyDarkTitleBar(QWidget* window, bool forceDark = false);

}
