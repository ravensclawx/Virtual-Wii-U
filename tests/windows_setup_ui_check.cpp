// Opt-in physical test. Only run on a dedicated test machine with a single
// supported USB adapter. --setup authorizes changing its driver to WinUSB.
#include "app/gui/real_gamepad.h"
#include "host/radio/windows_adapter.h"
#include <QApplication>
#include <QMessageBox>
#include <QPushButton>
#include <QTimer>
#include <cstdio>

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    if (argc != 2) return 1;
    const QString mode = argv[1];
    if (mode != "--setup" && mode != "--cancel" && mode != "--ready" && mode != "--cancel-restore") return 1;
    int count = 0;
    bool bound = false;
    winadapter::Visit([&](auto& d, auto, auto&) { ++count; bound = d.winusb; return true; });
    bool restore = mode == "--cancel-restore";
    if (count != 1 || bound != (restore || mode == "--ready")) return 2;

    QWidget window;
    QTimer timer;
    bool asked = false, failed = false;
    QObject::connect(&timer, &QTimer::timeout, [&] {
        auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (!box) return;
        printf("Dialog: %s\n", qPrintable(box->text()));
        auto* action = box->findChild<QPushButton*>("confirmAdapterChange");
        if (!action || asked || box->defaultButton() != box->button(QMessageBox::Cancel)) {
            failed = true;
            box->reject();
            return;
        }
        asked = true;
        if (mode == "--setup" && action->text() == "Set Up Adapter") action->click();
        else box->reject();
    });
    timer.start(100);
    bool ok = app::gui::PrepareWindowsAdapter(&window, 0, restore);
    printf("Confirmation=%d, ready=%d\n", asked, ok);
    return failed || asked != (mode != "--ready") || ok != (mode == "--setup" || mode == "--ready") ? 3 : 0;
}
