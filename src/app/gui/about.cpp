// About Virtual Wii U: the name, version, and attribution note.
#include "app/gui/design.h"
#include "app/gui/dialogs.h"
#include "app/ui.h"
#include <QDialog>
#include <QLabel>
#include <QMainWindow>
#include <QVBoxLayout>

#ifndef VWU_VERSION
#define VWU_VERSION ""
#endif

namespace app {

namespace {
QDialog* g_about = nullptr;
}

namespace gui {
void DropAbout() { delete g_about; g_about = nullptr; }
}

void ShowAbout() {
    if (!g_about) {
        g_about = new QDialog(nullptr, Qt::Window | Qt::WindowTitleHint | Qt::WindowCloseButtonHint);
        g_about->setObjectName("aboutWindow");
        g_about->setWindowTitle("About Virtual Wii U");
        auto* l = new QVBoxLayout(g_about);
        l->setContentsMargins(28, 24, 28, 28);
        l->setSpacing(6);
        l->setSizeConstraint(QLayout::SetFixedSize);
        auto* name = new QLabel("Virtual Wii U");
        QFont f = gui::ScaledFont(name->font(), 1.8);
        f.setWeight(QFont::DemiBold);
        name->setFont(f);
        name->setAlignment(Qt::AlignCenter);
        l->addWidget(name);
        auto* version = gui::Hint(QString("Version %1").arg(VWU_VERSION));
        version->setAlignment(Qt::AlignCenter);
        l->addWidget(version);
        l->addSpacing(10);
        auto* note = gui::Hint("A Wii U emulator. Unaffiliated with Nintendo.");
        note->setAlignment(Qt::AlignCenter);
        l->addWidget(note);
        g_about->setMinimumWidth(340);
        g_about->adjustSize();
        if (QWidget* mw = gui::MainWindow()) g_about->move(mw->frameGeometry().center() - g_about->rect().center());
    }
    g_about->show();
    gui::ApplyDarkTitleBar(g_about);
    g_about->raise();
    g_about->activateWindow();
}

}
