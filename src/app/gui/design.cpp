#include "app/gui/design.h"
#include <QApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QScreen>
#include <QScrollBar>
#include <QVBoxLayout>
#include <cmath>
#ifdef _WIN32
#include <windows.h>
#include <dwmapi.h>
#endif

namespace app::gui {

namespace {
constexpr int kSide = 20, kTop = 18, kInset = 14, kRow = 40;
constexpr double kRadius = 10;
}

QColor StageColour() { return QColor::fromRgbF(0.075f, 0.078f, 0.086f); }

bool DarkPalette(const QPalette& p) { return p.color(QPalette::Window).lightness() < 128; }

Group::Group(QWidget* parent) : QFrame(parent) { setAttribute(Qt::WA_StyledBackground, false); }

void Group::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const bool dark = DarkPalette(palette());
    const QColor fill = dark ? QColor(255, 255, 255, 12) : QColor(255, 255, 255, 184);
    const QColor edge = dark ? QColor(255, 255, 255, 18) : QColor(0, 0, 0, 20);
    p.setPen(QPen(edge, 1));
    p.setBrush(fill);
    p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), kRadius, kRadius);
}

QScrollArea* ScrollBody(QWidget* content) {
    class Body final : public QScrollArea {
        QSize sizeHint() const override {
            return widget()->sizeHint().expandedTo(widget()->minimumSizeHint()).expandedTo(widget()->minimumSize());
        }
    };
    auto* body = new Body;
    body->setFrameShape(QFrame::NoFrame);
    body->setWidgetResizable(true);
    body->setWidget(content);
    body->viewport()->setAutoFillBackground(false);
    content->setAutoFillBackground(false);
    return body;
}

void FitDialog(QWidget* dialog) {
    dialog->ensurePolished();
    const QSize available = dialog->screen()->availableGeometry().size() - QSize(16, 64);
    QSize preferred = dialog->sizeHint();
    if (preferred.height() > available.height()) {
        if (auto* scroll = dialog->findChild<QScrollArea*>())
            preferred.rwidth() += scroll->verticalScrollBar()->sizeHint().width();
    }
    dialog->resize(preferred.boundedTo(available));
}

QFont ScaledFont(QFont font, double scale) {
    if (font.pixelSize() > 0) font.setPixelSize(qRound(font.pixelSize() * scale));
    else font.setPointSizeF(font.pointSizeF() * scale);
    return font;
}

Form::Form(int width, QWidget* parent) : QWidget(parent), preferredWidth_(width) {
    layout_ = new QVBoxLayout(this);
    layout_->setContentsMargins(kSide, kTop, kSide, kTop);
    layout_->setSpacing(0);
    layout_->setAlignment(Qt::AlignTop);
}

QSize Form::sizeHint() const {
    return QWidget::sizeHint().expandedTo(QSize(preferredWidth_, 0));
}

QLabel* Heading(const QString& text, QWidget* parent) {
    auto* l = new QLabel(text, parent);
    QFont f = l->font();
    f.setWeight(QFont::DemiBold);
    l->setFont(f);
    return l;
}

QLabel* Hint(const QString& text, QWidget* parent) {
    auto* l = new QLabel(text, parent);
    l->setFont(ScaledFont(l->font(), 0.92));
    QPalette pal = l->palette();
    QColor c = pal.color(QPalette::WindowText);
    c.setAlphaF(0.74f);
    pal.setColor(QPalette::WindowText, c);
    l->setPalette(pal);
    return l;
}

void Form::Section(const QString& header) {
    if (rows_) layout_->addSpacing(20);
    if (!header.isEmpty()) {
        auto* h = Heading(header);
        h->setContentsMargins(6, 0, 6, 0);
        layout_->addWidget(h);
        layout_->addSpacing(6);
    }
    auto* group = new Group;
    rows_ = new QVBoxLayout(group);
    rows_->setContentsMargins(0, 0, 0, 0);
    rows_->setSpacing(0);
    layout_->addWidget(group);
}

QWidget* Form::Row(const QString& title, std::initializer_list<QWidget*> controls) {
    if (!rows_) Section({});
    if (rows_->count() > 0) {
        // A hairline between rows, inset as on the Mac.
        auto* line = new QWidget;
        line->setFixedHeight(1);
        auto* inner = new QFrame(line);
        inner->setFrameShape(QFrame::NoFrame);
        inner->setAutoFillBackground(true);
        QPalette pal = inner->palette();
        QColor c = pal.color(QPalette::WindowText);
        c.setAlphaF(0.1f);
        pal.setColor(QPalette::Window, c);
        inner->setPalette(pal);
        auto* hl = new QHBoxLayout(line);
        hl->setContentsMargins(kInset, 0, kInset, 0);
        hl->addWidget(inner);
        rows_->addWidget(line);
    }
    auto* row = new QWidget;
    row->setMinimumHeight(kRow);
    auto* h = new QHBoxLayout(row);
    h->setContentsMargins(kInset, 4, kInset, 4);
    h->setSpacing(8);
    if (!title.isEmpty()) {
        auto* label = new QLabel(title);
        h->addWidget(label);
        for (QWidget* c : controls) if (c && c->accessibleName().isEmpty()) c->setAccessibleName(title);
    }
    h->addStretch(1);
    for (QWidget* c : controls) if (c) h->addWidget(c, 0, Qt::AlignVCenter);
    rows_->addWidget(row);
    return row;
}

QLabel* Form::Footer(const QString& text) {
    auto* f = Hint(text);
    f->setWordWrap(true);
    f->setContentsMargins(6, 6, 6, 0);
    layout_->addWidget(f);
    return f;
}

void Form::Buttons(std::initializer_list<QAbstractButton*> buttons) {
    layout_->addSpacing(20);
    auto* h = new QHBoxLayout;
    h->setSpacing(10);
    h->addStretch(1);
    for (QAbstractButton* b : buttons) {
        b->setMinimumWidth(92);
        h->addWidget(b);
    }
    layout_->addLayout(h);
}

Switch::Switch(QWidget* parent) : QAbstractButton(parent) {
    setCheckable(true);
    setCursor(Qt::PointingHandCursor);
    setFocusPolicy(Qt::TabFocus);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
}

void Switch::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const QRectF track = QRectF(1, 1, width() - 2, height() - 2);
    const double r = track.height() / 2;
    QColor on = palette().color(QPalette::Highlight);
    QColor off = palette().color(QPalette::WindowText);
    off.setAlphaF(DarkPalette(palette()) ? 0.22f : 0.14f);
    QColor fill = isChecked() ? on : off;
    if (!isEnabled()) fill.setAlphaF(fill.alphaF() * 0.45f);
    p.setPen(Qt::NoPen);
    p.setBrush(fill);
    p.drawRoundedRect(track, r, r);
    const double d = track.height() - 4;
    const double x = isChecked() ? track.right() - 2 - d : track.left() + 2;
    p.setBrush(QColor(255, 255, 255, isEnabled() ? 255 : 180));
    p.setPen(QPen(QColor(0, 0, 0, 40), 0.5));
    p.drawEllipse(QRectF(x, track.top() + 2, d, d));
    if (hasFocus()) {
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(on, 1.5));
        p.drawRoundedRect(track.adjusted(-0.5, -0.5, 0.5, 0.5), r, r);
    }
}

namespace {

// The symbols, in a 20 x 20 box, after the SF Symbols the Mac's toolbar used.
void DrawGlyph(QPainter& p, Glyph g, const QColor& c) {
    QPen pen(c, 1.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setPen(pen);
    p.setBrush(Qt::NoBrush);
    switch (g) {
    case Glyph::Disc:
        p.drawEllipse(QPointF(10, 10), 7.5, 7.5);
        p.drawEllipse(QPointF(10, 10), 2.2, 2.2);
        p.setPen(QPen(c, 1.1, Qt::SolidLine, Qt::RoundCap));
        p.drawArc(QRectF(4.6, 4.6, 10.8, 10.8), 100 * 16, 60 * 16);
        break;
    case Glyph::Power:
        p.drawArc(QRectF(3, 3.5, 14, 14), 125 * 16, 290 * 16);
        p.drawLine(QPointF(10, 2.2), QPointF(10, 9.5));
        break;
    case Glyph::BothScreens:
        p.drawRoundedRect(QRectF(3.5, 2.5, 13, 7), 1.6, 1.6);
        p.drawRoundedRect(QRectF(5.5, 11.5, 9, 6), 1.6, 1.6);
        break;
    case Glyph::Tv:
        p.drawRoundedRect(QRectF(2.5, 3.5, 15, 10.5), 2, 2);
        p.drawLine(QPointF(7, 17), QPointF(13, 17));
        break;
    case Glyph::GamePad: {
        // The Mac's GamePadGlyph: a rounded body, its screen, a stick on each side, a cross and four buttons.
        p.drawRoundedRect(QRectF(1, 5, 18, 10.5), 3.4, 3.4);
        p.drawRoundedRect(QRectF(6, 7.3, 8, 5.4), 0.8, 0.8);
        p.setPen(Qt::NoPen);
        p.setBrush(c);
        p.drawEllipse(QPointF(3.6, 8.1), 0.95, 0.95);
        p.drawEllipse(QPointF(16.4, 8.1), 0.95, 0.95);
        p.drawRect(QRectF(2.6, 11.0, 2.2, 0.8));
        p.drawRect(QRectF(3.3, 10.3, 0.8, 2.2));
        for (auto [x, y] : {std::pair{16.2, 10.4}, {16.2, 12.4}, {15.2, 11.4}, {17.2, 11.4}}) p.drawEllipse(QPointF(x, y), 0.5, 0.5);
        break;
    }
    case Glyph::Controller: {
        QPainterPath body;
        body.moveTo(5.5, 5.5);
        body.lineTo(14.5, 5.5);
        body.cubicTo(17.5, 5.5, 19, 12, 18.5, 15);
        body.cubicTo(18, 17.5, 15.5, 16.5, 14, 13.5);
        body.lineTo(6, 13.5);
        body.cubicTo(4.5, 16.5, 2, 17.5, 1.5, 15);
        body.cubicTo(1, 12, 2.5, 5.5, 5.5, 5.5);
        p.drawPath(body);
        p.setPen(QPen(c, 1.3, Qt::SolidLine, Qt::RoundCap));
        p.drawLine(QPointF(4.3, 9.5), QPointF(7.3, 9.5));
        p.drawLine(QPointF(5.8, 8), QPointF(5.8, 11));
        p.setPen(Qt::NoPen);
        p.setBrush(c);
        p.drawEllipse(QPointF(13.6, 8.6), 0.9, 0.9);
        p.drawEllipse(QPointF(15.2, 10.4), 0.9, 0.9);
        break;
    }
    case Glyph::Speaker: {
        QPainterPath s;
        s.moveTo(2.5, 7.5); s.lineTo(5.5, 7.5); s.lineTo(9.5, 4); s.lineTo(9.5, 16); s.lineTo(5.5, 12.5); s.lineTo(2.5, 12.5);
        s.closeSubpath();
        p.drawPath(s);
        p.drawArc(QRectF(8.5, 6.5, 6, 7), 50 * 16, -100 * 16);
        p.drawArc(QRectF(8, 3.5, 10, 13), 50 * 16, -100 * 16);
        break;
    }
    case Glyph::Wifi:
        p.drawArc(QRectF(1.5, 4, 17, 17), 45 * 16, 90 * 16);
        p.drawArc(QRectF(4.5, 7.5, 11, 11), 45 * 16, 90 * 16);
        p.drawArc(QRectF(7.5, 11, 5, 5), 45 * 16, 90 * 16);
        p.setPen(Qt::NoPen);
        p.setBrush(c);
        p.drawEllipse(QPointF(10, 16.3), 1.2, 1.2);
        break;
    case Glyph::Antenna:
        p.drawArc(QRectF(1.5, 3, 8, 14), 110 * 16, 140 * 16);
        p.drawArc(QRectF(4.5, 6, 5, 8), 110 * 16, 140 * 16);
        p.drawArc(QRectF(10.5, 3, 8, 14), 70 * 16, -140 * 16);
        p.drawArc(QRectF(10.5, 6, 5, 8), 70 * 16, -140 * 16);
        p.setPen(Qt::NoPen);
        p.setBrush(c);
        p.drawEllipse(QPointF(10, 10), 1.6, 1.6);
        break;
    case Glyph::More:
        p.setPen(Qt::NoPen);
        p.setBrush(c);
        for (double x : {4.5, 10.0, 15.5}) p.drawEllipse(QPointF(x, 10), 1.5, 1.5);
        break;
    }
}

} // namespace

QIcon GlyphIcon(Glyph glyph, const QColor& colour, int size) {
    QIcon icon;
    for (int scale : {1, 2}) {
        QPixmap pm(size * scale, size * scale);
        pm.fill(Qt::transparent);
        QPainter p(&pm);
        p.setRenderHint(QPainter::Antialiasing);
        p.scale(size * scale / 20.0, size * scale / 20.0);
        DrawGlyph(p, glyph, colour);
        p.end();
        pm.setDevicePixelRatio(scale);
        icon.addPixmap(pm, QIcon::Normal);
        // Disabled: the same, faint.
        QPixmap faint(pm.size());
        faint.setDevicePixelRatio(scale); // match the source before QPainter maps logical pixels
        faint.fill(Qt::transparent);
        QPainter q(&faint);
        q.setOpacity(0.35);
        q.drawPixmap(0, 0, pm);
        q.end();
        icon.addPixmap(faint, QIcon::Disabled);
    }
    return icon;
}

void ApplyDarkTitleBar(QWidget* window, bool forceDark) {
#ifdef _WIN32
    if (!window) return;
    const HWND hwnd = reinterpret_cast<HWND>(window->winId());
    if (!hwnd) return;
    const BOOL dark = (forceDark || DarkPalette(window->palette())) ? TRUE : FALSE;
    constexpr DWORD kUseImmersiveDarkMode = 20;
    DwmSetWindowAttribute(hwnd, kUseImmersiveDarkMode, &dark, sizeof(dark));
#else
    (void)window;
    (void)forceDark;
#endif
}

} // namespace app::gui
