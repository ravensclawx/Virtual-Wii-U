// Exercise the real Qt dialogs with no display, console image or user preferences.
#include "app/frontend.h"
#include "app/gui/dialogs.h"
#include "app/gui/design.h"
#include "app/prefs.h"
#include "app/ui.h"
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSlider>
#include <QTemporaryDir>
#include <QTimer>
#include <QWindow>
#include <cstdio>
#include <cstdlib>

namespace {
void Require(bool ok, const QString& message) {
    if (!ok) {
        qCritical().noquote() << message;
        std::exit(1);
    }
}

template<class T> T* Find(QWidget* parent, const char* name) {
    auto* w = parent->findChild<T*>(name);
    Require(w != nullptr, QString("Missing %1").arg(name));
    return w;
}

void Settle() {
    for (int i = 0; i < 6; ++i) QApplication::processEvents();
}

void Check(QWidget* w, const QString& name) {
    Require(w && w->isVisible(), name + " did not open");
    Settle();
    auto* scroll = w->findChild<QScrollArea*>();
    Require(scroll && scroll->viewport()->height() > 50, name + " inaccessible body");
    if (const auto dir = qEnvironmentVariable("VWU_UI_SNAPSHOTS"); !dir.isEmpty()) {
        const QString path = QDir(dir).filePath(QString("%1-%2.png").arg(name).arg(w->font().pixelSize()));
        Require(w->grab().save(path), "Failed to save " + path);
    }
    Require(scroll->horizontalScrollBar()->maximum() == 0, name + " horizontal overflow");
    for (auto* b : w->findChildren<QPushButton*>()) {
        if (!b->isVisible()) continue;
        const auto id = b->objectName();
        Require(b->parentWidget()->rect().contains(b->geometry()), name + " clipped button " + id);
        if (id.startsWith("key_") || id.startsWith("pad_")) {
            Require(b->width() >= 72 && b->height() >= 22, name + " collapsed binding " + id);
            for (auto* other : b->parentWidget()->findChildren<QPushButton*>())
                Require(b == other || !b->geometry().intersects(other->geometry()), name + " overlapping " + id);
        }
    }
    for (auto* l : w->findChildren<QLabel*>()) {
        if (!l->isVisible() || l->text().isEmpty() || l->wordWrap()) continue;
        Require(l->width() >= l->minimumSizeHint().width() && l->height() >= l->minimumSizeHint().height(),
                name + " clipped " + l->text());
    }
}

void Key(QObject* target, int key) {
    for (auto type : {QEvent::KeyPress, QEvent::KeyRelease}) {
        QKeyEvent event(type, key, Qt::NoModifier);
        QApplication::sendEvent(target, &event);
    }
}

void Exercise(int pixels, bool dark) {
    QFont font = QApplication::font();
    font.setPixelSize(pixels);
    QApplication::setFont(font);
    QPalette palette = QApplication::palette();
    if (dark) {
        for (auto role : {QPalette::Window, QPalette::Button, QPalette::Base}) palette.setColor(role, QColor("#25262a"));
        for (auto role : {QPalette::WindowText, QPalette::ButtonText, QPalette::Text}) palette.setColor(role, Qt::white);
    }
    QApplication::setPalette(palette);
    app::Ui ui;
    app::Frontend frontend;
    ui.frontend = &frontend;
    QTimer::singleShot(0, [] {
        auto* setup = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        Require(setup, "Missing setup dialog");
        setup->resize(720, 470);
        Check(setup, "setup");
        auto* start = Find<QPushButton>(setup, "start");
        auto* field = Find<QLineEdit>(setup, "keyCommon");
        Require(field->echoMode() == QLineEdit::Password && field->text().isEmpty(), "Unisolated key input");
        field->setText("incomplete");
        start->click();
        Settle();
        Require(field->hasFocus() && field->hasSelectedText() && !field->accessibleDescription().isEmpty(),
                "Setup did not identify invalid field");
        field->clear();
        Require(field->accessibleDescription().isEmpty(), "Stale validation message");
        for (auto name : {"keyCommon", "keyVwiiCommon", "keyStarbuck", "keyEspresso"})
            Find<QLineEdit>(setup, name)->setText(QString(32, '0'));
        auto* ssl = Find<QLineEdit>(setup, "keySslRsa");
        ssl->setText("incomplete");
        start->click();
        Settle();
        Require(ssl->hasFocus() && !ssl->visibleRegion().isEmpty() && !start->visibleRegion().isEmpty(),
                "Optional Wii mode field blocked setup or error is offscreen");
        for (auto* edit : setup->findChildren<QLineEdit*>()) edit->clear();
        setup->reject();
    });
    Require(!app::RunSetup(ui.dataFolder), "Unexpected installation");
    QTimer::singleShot(0, [] {
        auto* alert = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        Require(alert && alert->informativeText().contains("slccmpt.bin.overlay"), "Storage error missing filename");
        alert->accept();
    });
    app::ShowStorageError("slccmpt.bin");
    app::ShowAbout();
    Settle();
    auto* about = app::gui::FindWidget("aboutWindow");
    Require(about && about->isVisible(), "About window missing");
    app::gui::DropAbout();
    app::ShowAudioSettings(ui);
    app::ShowNetworkSettings(ui);
    app::ShowGamePadAccess(ui);
    app::ShowDownloader(ui);
    for (auto name : {"audioWindow", "connectionWindow", "accessWindow", "installWindow"})
        Check(app::gui::FindWidget(name), name);
    auto* audio = app::gui::FindWidget("audioWindow");
    Find<QSlider>(audio, "tvVolume")->setValue(375);
    Require(ui.settings.tvVolume == 0.375f, "TV volume did not update");
    auto* access = app::gui::FindWidget("accessWindow");
    auto* camBox = Find<QComboBox>(access, "cameraDevice");
    camBox->setCurrentIndex(0);
    QMetaObject::invokeMethod(camBox, "activated", Q_ARG(int, 0));
    Require(!ui.settings.padCamera, "Camera disable did not update");

    app::ShowInputSettings(ui);
    auto* input = app::gui::FindWidget("inputWindow");
    Check(input, "input");
    input->resize(720, 480);
    for (auto name : {"segPro", "segRemote", "segKeyboard", "segGamePad"}) {
        auto* tab = Find<QPushButton>(input, name);
        tab->click();
        Check(input, name);
        Require(tab->isChecked(), "Wrong controller selected");
        if (tab->objectName() == "segPro") {
            Find<QComboBox>(input, "proControllerType")->setCurrentIndex(2);
            Require(ui.input.pro.classic == 2, "Classic Controller Pro not selected");
        } else if (tab->objectName() == "segRemote") {
            Require(!Find<QAbstractButton>(input, "nunchuk")->isEnabled(), "Nunchuk port already occupied");
        } else if (tab->objectName() == "segKeyboard") {
            const bool connected = ui.settings.usbKeyboard;
            auto* usb = Find<QAbstractButton>(input, "usbKeyboard");
            usb->click();
            Require(ui.settings.usbKeyboard != connected, "USB keyboard switch did not update");
            usb->click();
        }
    }
    auto* binding = Find<QPushButton>(input, "key_0");
    Require(binding->focusPolicy() & Qt::TabFocus, "Cannot focus binding");
    binding->setFocus();
    Key(binding, Qt::Key_Space);
    Require(binding->accessibleDescription() == "Press a key", "Keyboard capture failed");
    input->resize(1150, 650);
    Settle();
    Require(binding->accessibleDescription() == "Press a key" && binding->hasFocus(), "Resize interrupted capture");
    Key(input->windowHandle(), Qt::Key_Escape);
    Require(binding->accessibleDescription() != "Press a key" && input->isVisible(), "Escape failed");
    Key(binding, Qt::Key_Delete);
    Require(ui.input.gamepad.keys[0] == 0, "Delete failed");
    input->resize(1200, 720);
    Check(input, "expanded");
    ui.settings.gamepad = app::GamepadMode::None;
    app::gui::RefreshInputWindow(ui);
    Require(!Find<QPushButton>(input, "segGamePad")->isVisible() && Find<QPushButton>(input, "segPro")->isChecked(),
            "Disabled GamePad still selected");
    app::gui::DropInputWindow();
    app::gui::DropSettingsWindows();
    app::gui::DropDownloader();
}
}

int main(int argc, char** argv) {
    QTemporaryDir home;
    Require(home.isValid(), "No temporary profile");
    for (auto key : {"HOME", "APPDATA", "LOCALAPPDATA", "XDG_CONFIG_HOME", "XDG_DATA_HOME"})
        Require(qputenv(key, home.path().toUtf8()), "Cannot isolate preferences");
    Require(QDir(QString::fromStdString(app::prefs::SettingsFolder())).absolutePath().startsWith(home.path() + "/"),
            "Preferences outside temporary profile");
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication application(argc, argv);
    // Disabled toolbar icons should only change opacity, including on Retina displays.
    const QIcon power = app::gui::GlyphIcon(app::gui::Glyph::Power, Qt::white);
    for (qreal scale : {1.0, 1.25, 1.5, 2.0}) {
        auto bounds = [&](QIcon::Mode mode) {
            QImage img = power.pixmap(QSize(20, 20), scale, mode).toImage();
            QRect ink;
            for (int y = 0; y < img.height(); ++y)
                for (int x = 0; x < img.width(); ++x)
                    if (qAlpha(img.pixel(x, y)) > 4) ink |= QRect(x, y, 1, 1);
            return ink;
        };
        const QRect normal = bounds(QIcon::Normal), disabled = bounds(QIcon::Disabled);
        Require(!normal.isEmpty() && disabled.adjusted(-1, -1, 1, 1).contains(normal) &&
                normal.adjusted(-1, -1, 1, 1).contains(disabled),
                QString("Power glyph changed geometry when disabled at %1x").arg(scale));
    }
    application.setQuitOnLastWindowClosed(false);
    Exercise(13, false);
    Exercise(20, true);
    return 0;
}
