// The control pipe's commands for the front end (app/control.h), so a script can open every window and menu and
// see what they show without a screenshot tool (GNOME's are closed to programs it did not start):
//   uishot FILE          the main window (with the view's picture, read back from Vulkan) to FILE, and every other
//                        window or open menu to FILE-<name>.png
//   uiopen NAME          a menu item by name (gui/main_window.cpp: insertDisc, viewTv, input, audio, install, about...)
//   uimenu TITLE         opens a menu of the menu bar (File, View, Console, GamePad, Settings, Window, Help)
//   uiclick NAME         clicks a button, by object name, in any window
//   uiset NAME VALUE     a combo box (the item whose text contains VALUE), text field, switch (on|off) or slider
//   uikey NAME [MS]      holds a key (an SDL scancode name: "L", "Space", "Escape") where the focus is
//   uimouse X Y [MS]     the left button held at a place in the view of the screens (its own coordinates)
//   uipress KEYS         a key sequence through Qt's whole path, shortcuts included ("Ctrl+2", "F11")
//   uikeys FILE [FILE..] the open installer's Import keys.txt… (a .txt) and Console Identity Import… (otp.bin, seeprom.bin)
//   uiclose              closes every window but the main one, and any open menu
//   uirestart [install]  the program restarts (after putting a staged system in place)
//   uiresize W H         the main window's size;   uifocus   brings it to the front;   uistate   prints the UI's state
#include "app/frontend.h"
#include "app/gui/keys.h"
#include "app/gui/dialogs.h"
#include "app/ui.h"
#include "app/window.h"
#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMainWindow>
#include <QMenu>
#include <QMenuBar>
#include <QPainter>
#include <QPointer>
#include <QKeySequence>
#include <QRegularExpression>
#include <QSlider>
#include <QTimer>
#include <QWindow>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_scancode.h>
#include <cstdio>
#include <functional>
#include <sstream>

namespace app::gui { bool ImportKeysFile(const std::string& path); }

// Qt's own way in for synthesised keys (exported by QtGui for QtTest): the event goes the whole way a system's key
// goes, shortcuts first.
Q_GUI_EXPORT void qt_handleKeyEvent(QWindow* window, QEvent::Type t, int k, Qt::KeyboardModifiers mods,
                                    const QString& text = QString(), bool autorep = false, ushort count = 1);
Q_GUI_EXPORT void qt_handleMouseEvent(QWindow* window, const QPointF& local, const QPointF& global, Qt::MouseButtons state,
                                      Qt::MouseButton button, QEvent::Type type, Qt::KeyboardModifiers mods, int timestamp);

namespace app {

namespace {

using namespace gui;

void Done(const std::string& what, bool ok = true) {
    std::printf("[UI] %s%s\n", what.c_str(), ok ? "" : " (failed)");
    std::fflush(stdout);
}

QString Name(QWidget* w) {
    QString n = w->objectName();
    if (n.isEmpty() && qobject_cast<QMenu*>(w)) n = "menu-" + static_cast<QMenu*>(w)->title().remove('&');
    if (n.isEmpty()) n = w->windowTitle();
    if (n.isEmpty()) n = w->metaObject()->className();
    n.replace(QRegularExpression("[^A-Za-z0-9_-]"), "_");
    return n;
}

void Shot(Ui& ui, const std::string& file) {
    QMainWindow* main = MainWindow();
    if (main && main->isVisible()) {
        QImage image = main->grab().toImage();
        // The view is a native window drawn by Vulkan, which a widget grab leaves empty: its picture is read back
        // and put in its place.
        const QImage picture = ui.window->Grab();
        if (QWidget* view = FindWidget("view"); view && !picture.isNull()) {
            QPainter p(&image);
            const QPoint at = view->mapTo(main, QPoint(0, 0));
            p.drawImage(QRect(at, view->size()), picture);
        }
        image.save(QString::fromStdString(file));
    }
    int n = 0;
    for (QWidget* w : QApplication::topLevelWidgets()) {
        if (w == main || !w->isVisible() || w->width() <= 1) continue;
        const QString path = QString::fromStdString(file).replace(QRegularExpression("\\.png$"), "") + "-" + Name(w) + ".png";
        w->grab().save(path);
        n++;
    }
    Done("shot " + file + " (+" + std::to_string(n) + ")");
}

QAction* FindAction(const QString& name) {
    QMainWindow* main = MainWindow();
    return main ? main->findChild<QAction*>(name) : nullptr;
}

QWidget* KeyTarget() {
    if (QWidget* modal = QApplication::activeModalWidget()) return modal;
    if (QWidget* active = QApplication::activeWindow()) return active;
    return MainWindow();
}

} // namespace

void UiCommand(Ui& ui, const std::string& line) {
    std::istringstream ls(line);
    std::string cmd;
    ls >> cmd;
    std::string rest;
    std::getline(ls >> std::ws, rest);
    const QString arg = QString::fromStdString(rest).trimmed();
    if (cmd == "uishot") {
        Shot(ui, rest);
    } else if (cmd == "uiopen") {
        QAction* a = FindAction(arg);
        if (a) a->trigger();
        Done("open " + rest, a != nullptr);
    } else if (cmd == "uimenu") {
        // uimenu TITLE [FILE]: with a file, the menu (and its submenus, FILE-<title>.png) drawn there as it would
        // open (a compositor may refuse a popup that no click opened); without, it opens.
        const qsizetype space = arg.indexOf(' ');
        const QString title = arg.left(space), file = space < 0 ? QString() : arg.mid(space + 1);
        QMainWindow* main = MainWindow();
        bool ok = false;
        if (main) for (QAction* a : main->menuBar()->actions()) {
            QMenu* menu = a->menu();
            if (!menu || a->text().remove('&').compare(title, Qt::CaseInsensitive) != 0) continue;
            ok = true;
            if (file.isEmpty()) {
                QMenuBar* bar = main->menuBar();
                menu->popup(bar->mapToGlobal(bar->actionGeometry(a).bottomLeft()));
                continue;
            }
            std::function<void(QMenu*, const QString&)> draw = [&](QMenu* m, const QString& path) {
                Q_EMIT m->aboutToShow();
                m->ensurePolished();
                m->adjustSize();
                m->grab().save(path);
                for (QAction* sub : m->actions())
                    if (sub->menu()) draw(sub->menu(), QString(path).replace(QRegularExpression("\\.png$"), "") + "-" +
                                                      sub->text().remove('&').replace(' ', '_') + ".png");
            };
            draw(menu, file);
        }
        Done("menu " + rest, ok);
    } else if (cmd == "uiclick") {
        auto* b = qobject_cast<QAbstractButton*>(FindWidget(arg));
        if (b) b->click();
        Done("click " + rest, b != nullptr);
    } else if (cmd == "uiset") {
        const qsizetype space = arg.indexOf(' ');
        const QString name = arg.left(space), value = space < 0 ? QString() : arg.mid(space + 1);
        QWidget* w = FindWidget(name);
        bool ok = true;
        if (auto* c = qobject_cast<QComboBox*>(w)) {
            const int i = c->findText(value, Qt::MatchContains);
            if (i >= 0) { c->setCurrentIndex(i); Q_EMIT c->activated(i); } else ok = false;
        } else if (auto* e = qobject_cast<QLineEdit*>(w)) {
            e->setText(value);
        } else if (auto* s = qobject_cast<QSlider*>(w)) {
            s->setValue(value.toInt());
        } else if (auto* b = qobject_cast<QAbstractButton*>(w); b && b->isCheckable()) {
            const bool on = value == "on" || value == "1";
            if (b->isChecked() != on) b->click();
        } else {
            ok = false;
        }
        Done("set " + rest, ok);
    } else if (cmd == "uikey") {
        // uikey NAME [MS]: the key held MS milliseconds (default 150), with its native scan code, as the system
        // would give it to the window that has the focus.
        std::istringstream rs(rest);
        std::string name;
        int ms = 150;
        rs >> name >> ms;
        const int sc = SDL_GetScancodeFromName(name.c_str());
        QWidget* target = KeyTarget();
        QPointer<QWindow> window = target ? target->windowHandle() : nullptr;
        if (sc != SDL_SCANCODE_UNKNOWN && window) {
            QKeyEvent press(QEvent::KeyPress, QtKeyOf(sc), Qt::NoModifier, NativeScanCodeOf(sc), NativeScanCodeOf(sc), 0);
            QApplication::sendEvent(window, &press);
            QTimer::singleShot(ms, [window, sc] {
                if (!window) return;
                QKeyEvent release(QEvent::KeyRelease, QtKeyOf(sc), Qt::NoModifier, NativeScanCodeOf(sc), NativeScanCodeOf(sc), 0);
                QApplication::sendEvent(window, &release);
            });
        }
        Done("key " + rest, sc != SDL_SCANCODE_UNKNOWN && window);
    } else if (cmd == "uimouse") {
        // uimouse X Y [MS]: the left button held MS ms (default 120) at X, Y of the view of the screens, its own pixels.
        double x = 0, y = 0;
        int ms = 120;
        std::istringstream(rest) >> x >> y >> ms;
        QPointer<QWindow> view = ui.window->View();
        if (view) {
            const QPointF at(x, y), global = view->mapToGlobal(at);
            qt_handleMouseEvent(view, at, global, Qt::NoButton, Qt::NoButton, QEvent::MouseMove, Qt::NoModifier, 0);
            qt_handleMouseEvent(view, at, global, Qt::LeftButton, Qt::LeftButton, QEvent::MouseButtonPress, Qt::NoModifier, 1);
            QTimer::singleShot(ms, [view, at, global] {
                if (view) qt_handleMouseEvent(view, at, global, Qt::NoButton, Qt::LeftButton, QEvent::MouseButtonRelease,
                                              Qt::NoModifier, 2);
            });
        }
        Done("mouse " + rest, view != nullptr);
    } else if (cmd == "uipress") {
        // uipress KEYS: a key sequence ("Ctrl+2", "F11", "Escape") through Qt's whole path, shortcuts included.
        const QKeySequence seq = QKeySequence::fromString(arg);
        QWindow* window = QGuiApplication::focusWindow();
        if (!window && MainWindow()) window = MainWindow()->windowHandle();
        const bool ok = !seq.isEmpty() && window;
        if (ok) {
            const QKeyCombination combo = seq[0];
            qt_handleKeyEvent(window, QEvent::KeyPress, combo.key(), combo.keyboardModifiers());
            qt_handleKeyEvent(window, QEvent::KeyRelease, combo.key(), combo.keyboardModifiers());
        }
        Done("press " + rest, ok);
    } else if (cmd == "uikeys") {
        Done("keys", ImportKeysFile(rest));
    } else if (cmd == "uiclose") {
        if (QWidget* popup = QApplication::activePopupWidget()) popup->close();
        for (QWidget* w : QApplication::topLevelWidgets())
            if (w != MainWindow() && w->isVisible() && w->isWindow()) {
                if (auto* d = qobject_cast<QDialog*>(w)) d->reject(); else w->close();
            }
        Done("close");
    } else if (cmd == "uirestart") {
        // uirestart [install]: what Restart Now does after Install System Software (with "install": the staged
        // system is put in place first), or after switching GamePads: the console off, the program started again.
        ui.applyStagedSystem = rest == "install";
        ui.restart = true;
        ui.frontend->turnOff.store(true);
        Done("restart " + rest);
    } else if (cmd == "uiresize") {
        int w = 0, h = 0;
        std::istringstream(rest) >> w >> h;
        if (MainWindow() && w > 0 && h > 0) MainWindow()->resize(w, h);
        Done("resize " + rest);
    } else if (cmd == "uifocus") {
        if (QMainWindow* m = MainWindow()) { m->raise(); m->activateWindow(); }
        Done("focus");
    } else if (cmd == "uistate") {
        QMainWindow* m = MainWindow();
        QWindow* focus = QGuiApplication::focusWindow();
        std::printf("[UI] state: main %dx%d%s%s, view mode %d, focus %s, windows:", m ? m->width() : 0, m ? m->height() : 0,
                    m && m->isFullScreen() ? " full screen" : "", m && m->isMaximized() ? " maximised" : "",
                    int(ui.window->GetViewMode()), focus ? focus->objectName().toStdString().c_str() : "(none)");
        for (QWidget* w : QApplication::topLevelWidgets())
            if (w->isVisible()) std::printf(" %s", Name(w).toStdString().c_str());
        if (QWidget* view = FindWidget("view"); view && m) {
            const QPoint at = view->mapTo(m, QPoint(0, 0));
            std::printf(", view at %d,%d size %dx%d", at.x(), at.y(), view->width(), view->height());
        }
        std::printf("\n");
        std::fflush(stdout);
    } else {
        Done("unknown command " + cmd, false);
    }
}

} // namespace app
