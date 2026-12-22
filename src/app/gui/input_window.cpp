// The Input window (gui/input_window.mm at macos-final): which controller the keyboard and the host's game
// controllers drive, each control's key and controller binding (click to set, right-click to clear), the
// controllers' profiles, pairing (Sync / Pair), the Wii Remote's options and the USB keyboard.
//
// Beside the Mac's: every control has a second button, its binding on a host game controller (app/input.h, PadBind),
// and the bar at the top chooses which host controller drives the emulated one ("Any Controller" or one of them).
#include "app/frontend.h"
#include "app/gui/design.h"
#include "app/gui/keys.h"
#include "app/gui/dialogs.h"
#include "app/ui.h"
#include "app/window.h"
#include "gamepad/gamepad.h"
#include "remote/wii_remote.h"
#include <QApplication>
#include <QButtonGroup>
#include <QComboBox>
#include <QDialog>
#include <QHBoxLayout>
#include <QGridLayout>
#include <algorithm>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QMainWindow>
#include <QMenu>
#include <QMouseEvent>
#include <QPushButton>
#include <QPainter>
#include <QScrollBar>
#include <QScreen>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWindow>
#include <SDL3/SDL_scancode.h>
#include <vector>

namespace app::gui {

namespace {

QString Str(const std::string& s) { return QString::fromStdString(s); }
const QString kHint = "Click or press Space to assign. Right-click or press Delete to clear.";

// A binding's button; right-click clears it.
class BindButton final : public QPushButton {
public:
    BindButton(int index, bool pad, std::function<void(int, bool)> clear) : index_(index), pad_(pad), clear_(std::move(clear)) {
        setObjectName(QString(pad ? "pad_%1" : "key_%1").arg(index));
        setAutoDefault(false);
        setFocusPolicy(Qt::StrongFocus);
        // Stable widths keep long controller names from shifting adjacent bindings.
        setFixedWidth(pad ? std::max(132, fontMetrics().horizontalAdvance("Left Stick Down") + 46)
                          : std::max(80, fontMetrics().horizontalAdvance("Shift") + 24));
        setMinimumHeight(26);
    }
    void SetBinding(const QString& text) {
        binding_ = text;
        setAccessibleDescription(text);
        UpdateText();
    }
    int index() const { return index_; }
    bool pad() const { return pad_; }
protected:
    void resizeEvent(QResizeEvent* event) override {
        QPushButton::resizeEvent(event);
        UpdateText();
    }
    void keyPressEvent(QKeyEvent* e) override {
        if (e->key() == Qt::Key_Delete || e->key() == Qt::Key_Backspace) {
            if (!e->isAutoRepeat()) clear_(index_, pad_);
            return;
        }
        QPushButton::keyPressEvent(e);
    }
    void mousePressEvent(QMouseEvent* e) override {
        if (e->button() == Qt::RightButton) { clear_(index_, pad_); return; }
        QPushButton::mousePressEvent(e);
    }
private:
    void UpdateText() {
        const int space = width() - 16 - (pad_ ? iconSize().width() + 6 : 0);
        QString label = binding_;
        // Asked of elidedText itself: its measure can differ from horizontalAdvance by a fraction of a pixel.
        if (pad_ && fontMetrics().elidedText(label, Qt::ElideRight, space) != label) {
            label.replace("Left Stick ", "L Stick ").replace("Right Stick ", "R Stick ");
            label.replace(" Up", " ↑").replace(" Down", " ↓").replace(" Left", " ←").replace(" Right", " →");
        }
        setText(fontMetrics().elidedText(label, Qt::ElideRight, space).replace("&", "&&"));
    }
    QString binding_;
    int index_;
    bool pad_;
    std::function<void(int, bool)> clear_;
};

// Neutral segmented tab button with a subtle Windows 11 Fluent accent indicator on the active tab.
class ControllerTab final : public QPushButton {
public:
    using QPushButton::QPushButton;
protected:
    void paintEvent(QPaintEvent* e) override {
        QPushButton::paintEvent(e);
        if (!isChecked()) return;
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        p.setBrush(palette().color(QPalette::Highlight));
        const double barW = std::min(28.0, width() * 0.28);
        p.drawRoundedRect(QRectF((width() - barW) / 2.0, height() - 3.0, barW, 2.5), 1.25, 1.25);
    }
};

// The host controller picker: the list is made again each time it opens (controllers come and go).
class DeviceBox final : public QComboBox {
public:
    std::function<void()> aboutToShow;
    void showPopup() override { if (aboutToShow) aboutToShow(); QComboBox::showPopup(); }
};

class InputWindow final : public QDialog {
public:
    explicit InputWindow(Ui& ui) : QDialog(nullptr, Qt::Window | Qt::WindowTitleHint | Qt::WindowCloseButtonHint), ui_(ui) {
        setObjectName("inputWindow");
        setWindowTitle("Input");
        auto* root = new QVBoxLayout(this);
        root->setContentsMargins(18, 14, 18, 14);
        root->setSpacing(14);


        // The bar: the host controller, which emulated controller, its profiles.
        auto* bar = new QHBoxLayout;
        bar->setSpacing(8);
        device_ = new DeviceBox;
        device_->setObjectName("hostController");
        device_->setMinimumWidth(116);
        device_->setAccessibleName("Host controller");
        device_->setToolTip("The game controller on this computer that drives it");
        device_->aboutToShow = [this] { FillDevices(); };
        connect(device_, &QComboBox::activated, this, [this] {
            Config().device = device_->currentData().toString().toStdString();
            ApplySettings(ui_);
        });
        deviceLabel_ = new QLabel("Controller");
        bar->addWidget(deviceLabel_);
        bar->addWidget(device_, 1);
        bar->addSpacing(10);
        auto* seg = new QWidget;
        seg->setObjectName("controllerSegments");
        seg->setAttribute(Qt::WA_StyledBackground, true);
        if (DarkPalette(palette())) {
            seg->setStyleSheet(
                "QWidget#controllerSegments { background: rgba(255,255,255,0.05); border: 1px solid rgba(255,255,255,0.09); border-radius: 7px; }"
                "QPushButton { background: transparent; border: 1px solid transparent; border-radius: 5px; padding: 5px 10px; color: #aeb2ba; }"
                "QPushButton:hover { background: rgba(255,255,255,0.07); color: #e6e8ec; }"
                "QPushButton:checked { background: rgba(255,255,255,0.16); border: 1px solid rgba(255,255,255,0.12); color: #ffffff; font-weight: 600; }");
        } else {
            seg->setStyleSheet(
                "QWidget#controllerSegments { background: rgba(0,0,0,0.05); border: 1px solid rgba(0,0,0,0.10); border-radius: 7px; }"
                "QPushButton { background: transparent; border: 1px solid transparent; border-radius: 5px; padding: 5px 10px; color: #4f545c; }"
                "QPushButton:hover { background: rgba(0,0,0,0.06); color: #1b1d21; }"
                "QPushButton:checked { background: #ffffff; border: 1px solid rgba(0,0,0,0.12); color: #111316; font-weight: 600; }");
        }
        auto* sl = new QHBoxLayout(seg);
        sl->setContentsMargins(3, 3, 3, 3);
        sl->setSpacing(2);
        segments_ = new QButtonGroup(this);
        const char* labels[4] = {"GamePad", "Pro Controller", "Wii Remote", "USB Keyboard"};
        const char* compactLabels[4] = {"GamePad", "Pro", "Remote", "Keyboard"};
        const bool compact = screen()->availableGeometry().width() < 600;
        const char* names[4] = {"segGamePad", "segPro", "segRemote", "segKeyboard"};
        for (int i = 0; i < 4; i++) {
            auto* b = new ControllerTab(compact ? compactLabels[i] : labels[i]);
            b->setAccessibleName(labels[i]);
            b->setObjectName(names[i]);
            b->setCheckable(true);
            b->setAutoDefault(false);
            b->setFocusPolicy(Qt::StrongFocus);
            b->setMinimumWidth(compact ? 80 : 112);
            segments_->addButton(b, i);
            sl->addWidget(b);
        }
        connect(segments_, &QButtonGroup::idClicked, this, [this](int id) { TabChanged(id); });
        root->addWidget(seg);
        profileLabel_ = new QLabel("Profile");
        bar->addWidget(profileLabel_);
        profile_ = new QComboBox;
        profile_->setObjectName("profile");
        profile_->setMinimumWidth(116);
        profile_->setAccessibleName("Profile");
        connect(profile_, &QComboBox::activated, this, [this] { ProfileSelected(); });
        bar->addWidget(profile_, 1);
        actions_ = new QToolButton;
        actions_->setObjectName("profileActions");
        actions_->setIcon(GlyphIcon(Glyph::More, palette().color(QPalette::WindowText)));
        actions_->setToolTip("Manage profiles");
        actions_->setAccessibleName("Manage profiles");
        actions_->setPopupMode(QToolButton::InstantPopup);
        auto* menu = new QMenu(actions_);
        saveAction_ = menu->addAction("Save Profile As…", this, [this] { SaveProfile(); });
        deleteAction_ = menu->addAction("Delete Profile", this, [this] { DeleteProfile(); });
        menu->addSeparator();
        menu->addAction("Restore Defaults", this, [this] { RestoreDefaults(); });
        connect(menu, &QMenu::aboutToShow, this, [this] { deleteAction_->setEnabled(profile_->currentIndex() > 0); });
        actions_->setMenu(menu);
        bar->addWidget(actions_);
        root->addLayout(bar);

        grid_ = new QWidget;
        grid_->setObjectName("bindings");
        scroll_ = ScrollBody(grid_);
        root->addWidget(scroll_, 1);

        auto* bottom = new QHBoxLayout;
        status_ = Hint(kHint);
        status_->setWordWrap(true);
        status_->setObjectName("inputStatus");
        bottom->addWidget(status_, 1);
        sync_ = new QPushButton("Sync");
        sync_->setAutoDefault(false);
        sync_->setObjectName("sync");
        sync_->setMinimumWidth(132);
        connect(sync_, &QPushButton::clicked, this, [this] { PressSync(); });
        bottom->addWidget(sync_);
        root->addLayout(bottom);

        padTimer_.setInterval(10);
        connect(&padTimer_, &QTimer::timeout, this, [this] { PollPad(); });
        qApp->installEventFilter(this);
    }
    ~InputWindow() override { qApp->removeEventFilter(this); }

    void Open(EmulatedController initial) {
        if (initial != type_ || grid_->layout() == nullptr) {
            CancelCapture();
            type_ = initial;
            keyboard_ = false;
            Rebuild();
        }
        Refresh();
        if (!testAttribute(Qt::WA_Resized)) {
            FitDialog(this);
            if (QWidget* mw = MainWindow()) move(mw->frameGeometry().center() - rect().center());
        }
        ApplyDarkTitleBar(this);
        show();
        raise();
        activateWindow();
    }

    void Refresh() {
        // With a real GamePad (or none built in) there is no GamePad for this computer's keys: its tab goes.
        const bool builtIn = ui_.settings.gamepad == GamepadMode::BuiltIn;
        segments_->button(0)->setVisible(builtIn);
        if (!builtIn && !keyboard_ && type_ == EmulatedController::GamePad) {
            CancelCapture();
            type_ = EmulatedController::ProController;
            ui_.input.active = type_;
            Rebuild();
        }
        segments_->button(keyboard_ ? 3 : int(type_))->setChecked(true);
        profileLabel_->setVisible(!keyboard_);
        profile_->setVisible(!keyboard_);
        actions_->setVisible(!keyboard_);
        sync_->setVisible(!keyboard_);
        device_->setVisible(!keyboard_);
        deviceLabel_->setVisible(!keyboard_);
        if (keyboard_) {
            if (usbKeyboard_) { QSignalBlocker b(usbKeyboard_); usbKeyboard_->setChecked(ui_.settings.usbKeyboard); }
            status_->setText("");
            return;
        }
        UpdatePairingStatus();
        RebuildProfiles();
        FillDevices();
        const ControllerConfig& cfg = Config();
        if (classic_) { QSignalBlocker b(classic_); classic_->setCurrentIndex(cfg.classic); }
        if (nunchuk_) {
            QSignalBlocker b(nunchuk_);
            nunchuk_->setEnabled(!ui_.input.pro.classic);
            nunchuk_->setChecked(!ui_.input.pro.classic && cfg.nunchuk);
            nunchuk_->setToolTip(ui_.input.pro.classic ? "The Classic Controller uses this port. Change the controller in the Pro Controller tab." : "");
        }
        if (pointer_) { QSignalBlocker b(pointer_); pointer_->setChecked(cfg.mousePointer); }
        if (capturing_ < 0)
            status_->setText(ui_.settings.usbKeyboard ? "Disconnect the USB keyboard to use controller keys." : kHint);
        Labels();
    }

    void UpdatePairingStatus() {
        if (keyboard_) return;
        if (type_ == EmulatedController::GamePad) {
            sync_->setText("Sync");
            sync_->setEnabled(gamepad::Running());
            sync_->setToolTip("Press the GamePad’s Sync button");
            return;
        }
        const auto kind = Kind();
        const auto& feedback = remote::TheFeedback(kind);
        const bool linked = feedback.linked.load();
        const bool pairing = feedback.pairing.load() || remote::TheHands(kind).sync.load() > 0;
        const bool paused = ui_.frontend->paused.load();
        sync_->setText(linked ? "Connected" : pairing ? "Pairing…" : "Pair");
        sync_->setEnabled(!linked && !pairing && !paused);
        sync_->setToolTip(linked || pairing ? QString() : paused ? "Resume the console to pair" : "Pair with the console in the Wii U Menu");
    }

    void CancelCapture() {
        if (capturing_ < 0) return;
        capturing_ = -1;
        padTimer_.stop();
        if (ui_.window) ui_.window->SetCaptureActive(false);
        status_->setText(kHint);
        Labels();
    }

protected:
    void closeEvent(QCloseEvent* e) override { CancelCapture(); QDialog::closeEvent(e); }
    void reject() override { if (capturing_ >= 0) { CancelCapture(); return; } QDialog::reject(); }

    // While a binding listens, the window's keys are taken here (Space, Return, Tab, arrows and Escape included).
    bool eventFilter(QObject* o, QEvent* e) override {
        if (e->type() == QEvent::Resize && o == scroll_->viewport()) Arrange();
        if (capturing_ >= 0 && e->type() == QEvent::KeyPress && o == windowHandle()) {
            auto* k = static_cast<QKeyEvent*>(e);
            if (k->modifiers() & Qt::ControlModifier) return false;   // the program's shortcuts
            if (k->isAutoRepeat()) return true;
            const int sc = ScancodeOf(*k);
            if (sc == SDL_SCANCODE_ESCAPE) { CancelCapture(); return true; }
            if (capturingPad_) return true;   // waiting for the controller
            if (sc == 0) return true;
            const int idx = capturing_;
            CancelCapture();
            Config().keys[size_t(idx)] = sc;
            ApplySettings(ui_);
            Labels();
            return true;
        }
        if (capturing_ >= 0 && e->type() == QEvent::KeyRelease && o == windowHandle()) return true;
        return QDialog::eventFilter(o, e);
    }

private:
    ControllerConfig& Config() { return ui_.input.For(type_); }
    remote::Kind Kind() const { return type_ == EmulatedController::ProController && !ui_.input.pro.classic ? remote::Kind::Pro : remote::Kind::Remote; }

    void TabChanged(int id) {
        CancelCapture();
        keyboard_ = id == 3;
        if (!keyboard_) {
            type_ = EmulatedController(id);
            ui_.input.active = type_;
        }
        Rebuild();
        if (keyboard_) Refresh();
        else ApplySettings(ui_);
    }

    // Move the existing groups, preserving keyboard focus and any pending assignment.
    void Arrange() {
        if (!columns_) return;
        int width = 316;
        for (auto* panel : panels_) width = std::max(width, panel->minimumSizeHint().width());
        const int count = !isVisible() && !testAttribute(Qt::WA_Resized) ? 3 : std::clamp((scroll_->viewport()->width() + 14) / (width + 14), 1, 3);
        if (count == across_) return;
        across_ = count;
        for (auto* panel : panels_) columns_->removeWidget(panel);
        for (int i = 0; i < 3; ++i) {
            panels_[i]->setMinimumWidth(width);
            columns_->addWidget(panels_[i], i / count, i % count, Qt::AlignTop);
        }
    }

    void Rebuild() {
        scroll_->verticalScrollBar()->setValue(0);
        columns_ = nullptr;
        across_ = 0;
        delete grid_->layout();
        for (QWidget* w : grid_->findChildren<QWidget*>(Qt::FindDirectChildrenOnly)) delete w;
        buttons_.clear();
        classic_ = nullptr;
        nunchuk_ = pointer_ = usbKeyboard_ = nullptr;
        auto* columns = new QGridLayout(grid_);
        columns->setAlignment(Qt::AlignTop);
        columns->setContentsMargins(0, 0, 0, 0);
        columns->setSpacing(14);
        if (keyboard_) {
            auto* form = new Form(500);
            form->Section("USB Keyboard");
            usbKeyboard_ = new Switch;
            usbKeyboard_->setObjectName("usbKeyboard");
            form->Row("Use This Computer’s Keyboard", usbKeyboard_);
            form->Footer("Type on your Wii U with this computer’s keyboard. Controller key assignments pause while "
                         "connected. Ctrl shortcuts and GamePad touch still work.");
            connect(usbKeyboard_, &QAbstractButton::toggled, this, [this](bool on) { ui_.settings.usbKeyboard = on; ApplySettings(ui_); });
            columns->addWidget(form, 0, 0, Qt::AlignHCenter | Qt::AlignTop);
            return;
        }
        int panel = 0;
        QVBoxLayout* col[3];
        for (auto& c : col) {
            auto* w = new QWidget(grid_);
            panels_[panel++] = w;
            c = new QVBoxLayout(w);
            c->setContentsMargins(0, 0, 0, 0);
            c->setSpacing(0);
        }
        auto group = [&](int column, const QString& title, int first, int count) {
            auto* h = Heading(title);
            h->setContentsMargins(6, 0, 0, 0);
            col[column]->addWidget(h);
            col[column]->addSpacing(5);
            auto* g = new Group;
            auto* rows = new QVBoxLayout(g);
            rows->setContentsMargins(12, 6, 8, 6);
            rows->setSpacing(1);
            for (int i = 0; i < count; ++i) {
                const int idx = first + i;
                auto* row = new QHBoxLayout;
                row->setSpacing(6);
                auto* label = new QLabel(QString::fromUtf8(ControlLabel(type_, idx)));
                label->setMinimumWidth(std::max(52, label->sizeHint().width()));
                row->addWidget(label, 1);
                for (bool pad : {false, true}) {
                    auto* b = new BindButton(idx, pad, [this](int index, bool p) { Clear(index, p); });
                    b->setAccessibleName(QString("%1, %2, %3").arg(title, label->text(), pad ? "controller" : "key"));
                    connect(b, &QPushButton::clicked, this, [this, b] { Clicked(b->index(), b->pad()); });
                    row->addWidget(b);
                    buttons_.push_back(b);
                }
                rows->addLayout(row);
            }
            col[column]->addWidget(g);
            col[column]->addSpacing(14);
        };
        if (type_ == EmulatedController::WiiRemote) {
            group(0, "Face Buttons", remote_ctrl::A, 4);
            group(0, "System Buttons", remote_ctrl::Plus, 3);
            auto* h = Heading("Wii Remote Options");
            h->setContentsMargins(6, 0, 0, 0);
            col[0]->addWidget(h);
            col[0]->addSpacing(5);
            auto* g = new Group;
            auto* rows = new QVBoxLayout(g);
            rows->setContentsMargins(12, 4, 12, 4);
            auto option = [&](const QString& title, const char* name, Switch*& sw) {
                auto* row = new QHBoxLayout;
                row->addWidget(new QLabel(title), 1);
                sw = new Switch;
                sw->setObjectName(name);
                sw->setAccessibleName(title);
                connect(sw, &QAbstractButton::toggled, this, [this] { OptionChanged(); });
                row->addWidget(sw);
                auto* holder = new QWidget;
                holder->setMinimumHeight(34);
                holder->setLayout(row);
                row->setContentsMargins(0, 0, 0, 0);
                rows->addWidget(holder);
            };
            option("Connect Nunchuk", "nunchuk", nunchuk_);
            option("Use Mouse as Pointer", "mousePointer", pointer_);
            col[0]->addWidget(g);
            group(1, "Directional Pad", remote_ctrl::DpadUp, 4);
            group(1, "Motion", remote_ctrl::Shake, 1);
            group(2, "Nunchuk Stick", remote_ctrl::NunchukUp, 4);
            group(2, "Nunchuk Buttons", remote_ctrl::NunchukC, 2);
        } else {
            // Both devices share the first 25 controls in the saved profile.
            static_assert(int(pro_ctrl::Count) == int(pad_ctrl::Power));
            group(0, "Face Buttons", pad_ctrl::A, 4);
            group(0, "Directional Pad", pad_ctrl::DpadUp, 4);
            group(0, "System Buttons", pad_ctrl::Plus, 3);
            group(1, "Left Stick", pad_ctrl::LStickUp, 5);
            group(1, "Right Stick", pad_ctrl::RStickUp, 5);
            group(2, "Shoulder Buttons", pad_ctrl::L, 4);
            if (type_ != EmulatedController::GamePad) {
                col[2]->addWidget(Heading("Controller"));
                classic_ = new QComboBox;
                classic_->setObjectName("proControllerType");
                classic_->setAccessibleName("Controller");
                classic_->addItems({"Wii U Pro Controller", "Classic Controller", "Classic Controller Pro"});
                col[2]->addWidget(classic_);
                auto* hint = new QLabel("Classic controllers connect through the Wii Remote and replace its Nunchuk.");
                hint->setWordWrap(true);
                col[2]->addWidget(hint);
                connect(classic_, &QComboBox::currentIndexChanged, this, [this](int i) {
                    Config().classic = i;
                    ApplySettings(ui_);
                    UpdatePairingStatus();
                });
            }
        }
        for (auto* c : col) c->addStretch(1);
        columns_ = columns;
        Arrange();
    }

    void Labels() {
        const ControllerConfig& cfg = Config();
        const QColor ink = palette().color(QPalette::ButtonText);
        QColor faint = ink;
        faint.setAlphaF(0.45f);
        for (BindButton* b : buttons_) {
            const int idx = b->index();
            const bool listening = idx == capturing_ && b->pad() == capturingPad_;
            QString text;
            if (listening) text = b->pad() ? "Press a button" : "Press a key";
            else if (b->pad()) text = Str(PadBindName(cfg.pad[size_t(idx)], cfg.device));   // as written on that controller
            else text = Str(KeyName(cfg.keys[size_t(idx)]));
            if (b->pad()) {
                const bool bound = cfg.pad[size_t(idx)].kind != PadBind::None;
                b->setIcon(GlyphIcon(Glyph::Controller, bound || listening ? ink : faint, 16));
                if (text.isEmpty()) text = "—";
            }
            b->setToolTip(listening ? QString() : text);
            QFont f = b->font();
            f.setBold(listening);
            b->setFont(f);
            b->SetBinding(text);
        }
    }

    void Clicked(int idx, bool pad) {
        if (capturing_ == idx && capturingPad_ == pad) { CancelCapture(); return; }
        CancelCapture();
        capturing_ = idx;
        capturingPad_ = pad;
        const QString name = QString::fromUtf8(ControlLabel(type_, idx));
        status_->setText(pad ? QString("Press a button or move a stick on a controller for %1, or press Escape to cancel.").arg(name)
                             : QString("Press a key for %1 or press Escape to cancel.").arg(name));
        Labels();
        if (ui_.window) ui_.window->SetCaptureActive(true);
        if (pad) {
            PadBind stale;
            while (CaptureHostPad(stale)) {}   // what was pressed before
            padDeadline_ = HostSeconds() + 10;
            padTimer_.start();
        }
    }

    void PollPad() {
        if (capturing_ < 0 || !capturingPad_) { padTimer_.stop(); return; }
        PadBind b;
        if (CaptureHostPad(b)) {
            const int idx = capturing_;
            CancelCapture();
            Config().pad[size_t(idx)] = b;
            ApplySettings(ui_);
            Labels();
        } else if (HostSeconds() > padDeadline_) {
            CancelCapture();
        }
    }

    void Clear(int idx, bool pad) {
        if (idx < 0 || idx >= ControlCount(type_)) return;
        CancelCapture();
        if (pad) Config().pad[size_t(idx)] = {};
        else Config().keys[size_t(idx)] = 0;
        ApplySettings(ui_);
        Labels();
    }

    void OptionChanged() {
        ControllerConfig& cfg = Config();
        if (type_ == EmulatedController::WiiRemote && nunchuk_ && pointer_) {
            if (nunchuk_->isEnabled()) cfg.nunchuk = nunchuk_->isChecked();
            cfg.mousePointer = pointer_->isChecked();
        }
        ApplySettings(ui_);
    }

    void FillDevices() {
        const std::string want = Config().device;
        device_->clear();
        device_->addItem("Any Controller", QString());
        int select = 0;
        for (const HostPad& p : ListHostPads()) {
            device_->addItem(Str(p.name), Str(p.id));
            if (p.id == want) select = device_->count() - 1;
        }
        if (!want.empty() && select == 0) {   // chosen before, not plugged in now
            device_->addItem("Not Connected", Str(want));
            select = device_->count() - 1;
        }
        device_->setCurrentIndex(select);
    }

    void PressSync() {
        if (type_ == EmulatedController::GamePad) { gamepad::PressSync(); return; }
        UpdatePairingStatus();
        if (!sync_->isEnabled()) return;
        // Both physical buttons. The console firmware still discovers and pairs the controller.
        remote::TheHands(Kind()).sync.fetch_add(1);
        ui_.frontend->consoleSync.fetch_add(1);
        UpdatePairingStatus();
    }

    void RebuildProfiles() {
        profile_->clear();
        profile_->addItem("Current Settings");
        for (const auto& n : ListInputProfiles(type_)) profile_->addItem(Str(n));
        profile_->setCurrentIndex(0);
    }

    void ProfileSelected() {
        CancelCapture();
        if (profile_->currentIndex() <= 0) return;
        const std::string name = profile_->currentText().toStdString();
        ControllerConfig loaded;
        if (LoadInputProfile(name, type_, loaded)) {
            Config() = loaded;
            ApplySettings(ui_);
            Refresh();
            profile_->setCurrentText(Str(name));
        }
    }

    void SaveProfile() {
        CancelCapture();
        bool ok = false;
        const QString name = QInputDialog::getText(this, "Save Profile", "Profile Name", QLineEdit::Normal, {}, &ok).trimmed();
        if (!ok || name.isEmpty()) return;
        SaveInputProfile(name.toStdString(), Config());
        RebuildProfiles();
        profile_->setCurrentText(name);
    }

    void DeleteProfile() {
        CancelCapture();
        if (profile_->currentIndex() <= 0) return;
        DeleteInputProfile(profile_->currentText().toStdString(), type_);
        RebuildProfiles();
    }

    void RestoreDefaults() {
        CancelCapture();
        Config() = ControllerConfig::Defaults(type_);
        ApplySettings(ui_);
    }

    Ui& ui_;
    EmulatedController type_ = EmulatedController::GamePad;
    bool keyboard_ = false;
    QButtonGroup* segments_;
    DeviceBox* device_;
    QLabel *deviceLabel_, *profileLabel_;
    QScrollArea* scroll_;
    QWidget* panels_[3]{};
    QGridLayout* columns_ = nullptr;
    int across_ = 0;
    QComboBox* profile_;
    QComboBox* classic_ = nullptr;
    QToolButton* actions_;
    QAction *saveAction_, *deleteAction_;
    QWidget* grid_;
    QLabel* status_;
    QPushButton* sync_;
    std::vector<BindButton*> buttons_;
    Switch *nunchuk_ = nullptr, *pointer_ = nullptr, *usbKeyboard_ = nullptr;
    int capturing_ = -1;          // the control listening for its binding, or -1
    bool capturingPad_ = false;   // ... for a controller's (else a key)
    double padDeadline_ = 0;
    QTimer padTimer_;
};

InputWindow* g_input = nullptr;

} // namespace

void RefreshInputWindow(Ui&) { if (g_input && g_input->isVisible()) g_input->Refresh(); }
void UpdatePairingStatus() { if (g_input) g_input->UpdatePairingStatus(); }
void DropInputWindow() { delete g_input; g_input = nullptr; }

} // namespace app::gui

namespace app {

void ShowInputSettings(Ui& ui) {
    if (!gui::g_input) gui::g_input = new gui::InputWindow(ui);
    gui::g_input->Open(ui.input.active);
}

}
