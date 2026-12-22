// Install System Software (gui/downloader_window.mm at macos-final): the region and version, the keys, the console's
// identity (otp.bin, seeprom.bin), then the download from Nintendo's servers with its progress, into
// system.staging of the data folder (app/install.h moves it in). From the menu it installs over the running
// system after a restart; at the first start it runs modal as "Set Up Virtual Wii U".
//
// Beside the Mac's: "Import keys…" fills the key fields from a keys file (the command line's --keys).
#include "app/frontend.h"
#include "app/gui/design.h"
#include "app/gui/dialogs.h"
#include "app/install.h"
#include "app/prefs.h"
#include "app/settings.h"
#include "app/ui.h"
#include "provision/keys.h"
#include "provision/manifests.h"
#include "provision/otp_seeprom.h"
#include "provision/provisioner.h"
#include <QApplication>
#include <QCloseEvent>
#include <QComboBox>
#include <QDialog>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QMessageBox>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QVBoxLayout>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <thread>

namespace app::gui {

namespace {

QString Str(const std::string& s) { return QString::fromStdString(s); }

class Downloader final : public QDialog {
public:
    Downloader(Ui* ui, bool modal) : QDialog(nullptr, (modal ? Qt::Dialog : Qt::Window) | Qt::WindowTitleHint | Qt::WindowCloseButtonHint),
                                     ui_(ui), modal_(modal) {
        setObjectName("installWindow");
        setWindowTitle(modal ? "Set Up Virtual Wii U" : "Install System Software");
        target_ = DefaultDataFolder();
        auto* root = new QVBoxLayout(this);
        root->setContentsMargins(0, 0, 0, 0);
        root->setSpacing(0);
        auto* content = new QWidget;
        auto* body = new QVBoxLayout(content);
        body->setContentsMargins(0, 0, 0, 0);
        body->setSpacing(0);
        body->setAlignment(Qt::AlignTop);
        scroll_ = ScrollBody(content);
        root->addWidget(scroll_, 1);
        if (modal) {
            auto* head = new QVBoxLayout;
            head->setContentsMargins(20, 20, 20, 2);
            head->setSpacing(4);
            auto* title = new QLabel("Welcome to Virtual Wii U");
            QFont f = ScaledFont(title->font(), 1.5);
            f.setBold(true);
            title->setFont(f);
            head->addWidget(title);
            head->addWidget(Hint("Download the system software to get started."));
            body->addLayout(head);
        }

        auto* form = new Form(500);
        form->Section("System Software");
        region_ = new QComboBox;
        region_->setObjectName("region");
        region_->addItems({"North America", "Europe", "Japan"});
        region_->setMinimumWidth(200);
        connect(region_, &QComboBox::activated, this, [this] { RefreshVersions(); RefreshIdentity(); SaveFields(); });
        form->Row("Region", region_);
        version_ = new QComboBox;
        version_->setObjectName("version");
        version_->setMinimumWidth(200);
        connect(version_, &QComboBox::activated, this, [this] { SaveFields(); });
        form->Row("Version", version_);
        RefreshVersions();

        form->Section("Encryption Keys");
        importKeys_ = new QPushButton("Import keys…");
        importKeys_->setObjectName("importKeys");
        connect(importKeys_, &QPushButton::clicked, this, [this] {
            const QString path = QFileDialog::getOpenFileName(this, "Choose keys.txt or a 64-byte Espresso OTP bank", {}, "Keys (*.txt *.bin);;All files (*)");
            if (!path.isEmpty()) ImportKeys(path.toStdString());
        });
        form->Row("Import or enter keys below", importKeys_);

        auto field = [&](const char* name, const QString& title) {
            auto* f = new QLineEdit;
            f->setObjectName(name);
            f->setEchoMode(QLineEdit::Password);
            f->setPlaceholderText("32 hexadecimal digits");
            f->setMinimumWidth(278);
            QFont mono = f->font();
            mono.setStyleHint(QFont::Monospace);
            mono.setFamily("monospace");
            f->setFont(mono);
            connect(f, &QLineEdit::textChanged, this, [this, f] {
                if (invalid_ == f) ClearError();
                SaveFields();
            });
            form->Row(title, f);
            return f;
        };
        common_ = field("keyCommon", "Wii U Common");
        vwii_ = field("keyVwiiCommon", "vWii Common");
        starbuck_ = field("keyStarbuck", "Starbuck Ancast");
        espresso_ = field("keyEspresso", "Espresso Ancast");
        vwiiAncast_ = field("keyVwiiAncast", "vWii Ancast");
        vwiiAncast_->setPlaceholderText("Required for Wii mode");
        form->Section("Online Services");
        ssl_ = field("keySslRsa", "SSL RSA");
        identity_ = new QLabel;
        identity_->setObjectName("identityStatus");
        identity_->setMinimumWidth(108);
        identity_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        clearIdentity_ = new QPushButton("Clear");
        clearIdentity_->setObjectName("clearIdentity");
        importIdentity_ = new QPushButton("Import…");
        importIdentity_->setObjectName("importIdentity");
        connect(clearIdentity_, &QPushButton::clicked, this, [this] { otp_.clear(); seeprom_.clear(); RefreshIdentity(); SaveFields(); });
        connect(importIdentity_, &QPushButton::clicked, this, [this] {
            const QStringList files = QFileDialog::getOpenFileNames(this,
                "Choose otp.bin and seeprom.bin from your Wii U for online services.");
            if (!files.isEmpty()) ApplyIdentityFiles(files);
        });
        form->Row("Identity", {identity_, clearIdentity_, importIdentity_});
        form->Footer("The SSL RSA key is required. Importing otp.bin and seeprom.bin from your Wii U is optional.");
        body->addWidget(form);

        // The footer: the stage of the work and its progress, and the buttons.
        auto* progressRow = new QHBoxLayout;
        progressRow->setContentsMargins(24, 0, 24, 0);
        progress_ = new QProgressBar;
        progress_->setObjectName("progress");
        progress_->setRange(0, 1000);
        progress_->setTextVisible(false);
        progress_->setFixedHeight(10);
        percent_ = new QLabel;
        percent_->setObjectName("percent");
        percent_->setMinimumWidth(48);
        percent_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        progressRow->addWidget(progress_, 1);
        progressRow->addWidget(percent_);
        progressBox_ = new QWidget;
        progressBox_->setLayout(progressRow);
        root->addWidget(progressBox_);

        auto* actions = new QHBoxLayout;
        actions->setContentsMargins(24, 12, 20, 16);
        actions->setSpacing(8);
        stage_ = new QLabel;
        stage_->setObjectName("stage");
        stage_->setWordWrap(true);
        actions->addWidget(stage_, 1);
        cancel_ = new QPushButton("Cancel");
        cancel_->setObjectName("cancel");
        cancel_->setMinimumWidth(96);
        start_ = new QPushButton("Download && Install");
        start_->setObjectName("start");
        start_->setMinimumWidth(96);
        start_->setDefault(true);
        connect(cancel_, &QPushButton::clicked, this, [this] { CancelOrClose(); });
        connect(start_, &QPushButton::clicked, this, [this] { Start(); });
        actions->addWidget(cancel_);
        actions->addWidget(start_);
        root->addLayout(actions);

        LoadFields();
        SetInputsEnabled(true);
        FitDialog(this);
        ApplyDarkTitleBar(this);
        // Keep the full form + footer visible without a tiny 1-line scrollbar when screen space allows.
        const QSize avail = screen()->availableGeometry().size() - QSize(16, 48);
        if (height() < avail.height()) resize(width(), std::min(avail.height(), height() + 28));
    }

    ~Downloader() override {
        cancel_flag_->store(true);
        if (worker_.joinable()) worker_.join();
    }

    void SetTarget(const std::string& folder) { if (!folder.empty()) target_ = folder; }
    bool Completed() const { return completed_; }
    const std::string& CompletedFolder() const { return completedFolder_; }
    void SetUi(Ui* ui) { ui_ = ui; }
    bool Running() const { return running_->load(); }

    // Fills the key fields from a keys.txt (the fields left as they are where the file has no key).
    void ImportKeys(const std::string& path) {
        std::ifstream in(std::filesystem::path(path), std::ios::binary);
        if (!in) { ShowAlert("Couldn’t read the keys file", path); return; }
        std::ostringstream ss;
        ss << in.rdbuf();
        provision::SystemKeys keys;
        if (!provision::ParseEspressoBank(ss.str(), keys)) provision::ParseKeysText(ss.str(), keys);
        auto put = [](QLineEdit* f, bool has, const std::array<uint8_t, 16>& k) { if (has) f->setText(Str(provision::ToHex16(k))); };
        put(common_, keys.hasCommon, keys.commonKey);
        put(vwii_, keys.hasVwiiCommon, keys.vwiiCommonKey);
        put(starbuck_, keys.hasStarbuck, keys.starbuckAncastKey);
        put(espresso_, keys.hasEspresso, keys.espressoAncastKey);
        put(vwiiAncast_, keys.hasVwiiAncast, keys.vwiiAncastKey);
        put(ssl_, keys.hasSslRsa, keys.sslRsaKey);
        if (!(keys.hasCommon || keys.hasVwiiCommon || keys.hasStarbuck || keys.hasEspresso || keys.hasVwiiAncast || keys.hasSslRsa))
            ShowAlert("No keys found", "The file has none of the keys this needs.");
        SaveFields();
    }

protected:
    void closeEvent(QCloseEvent* e) override {
        if (running_->load()) { CancelOrClose(); e->ignore(); return; }
        SaveFields();
        QDialog::closeEvent(e);
    }
    void reject() override {
        if (running_->load()) { CancelOrClose(); return; }
        QDialog::reject();
    }

private:
    void RefreshVersions() {
        std::string prev;
        const int prevIdx = version_->currentIndex();
        if (prevIdx > 0 && size_t(prevIdx) < versions_.size()) prev = versions_[size_t(prevIdx)].id;
        versions_ = provision::AvailableFirmwareVersions(provision::Region(region_->currentIndex()));
        version_->clear();
        int select = 0;
        for (size_t i = 0; i < versions_.size(); i++) {
            version_->addItem(i ? Str(versions_[i].id) : "Latest · " + Str(versions_[i].id));
            if (!prev.empty() && versions_[i].id == prev) select = int(i);
        }
        if (version_->count() > 0) version_->setCurrentIndex(select);
    }

    void SelectVersion(const std::string& want) {
        for (size_t i = 0; i < versions_.size(); i++)
            if (versions_[i].id == want) { version_->setCurrentIndex(int(i)); break; }
    }

    // The fields as they were left (settings.ini, Provision.*; the Mac kept them in its user defaults).
    void LoadFields() {
        loading_ = true;
        if (auto r = prefs::Get("Provision.Region")) {
            region_->setCurrentIndex(std::clamp(std::atoi(r->c_str()), 0, 2));
            RefreshVersions();
        }
        const std::string ver = prefs::Get("Provision.Version").value_or("");
        if (!ver.empty()) SelectVersion(ver);
        auto restore = [](QLineEdit* f, const char* key) { if (auto v = prefs::Get(key); v && !v->empty()) f->setText(Str(*v)); };
        restore(common_, "Provision.KeyCommon");
        restore(vwii_, "Provision.KeyVwiiCommon");
        restore(starbuck_, "Provision.KeyStarbuck");
        restore(espresso_, "Provision.KeyEspresso");
        restore(vwiiAncast_, "Provision.KeyVwiiAncast");
        restore(ssl_, "Provision.KeySslRsa");
        std::error_code ec;
        if (auto otp = prefs::Get("Provision.OtpPath"); otp && !otp->empty() && std::filesystem::exists(*otp, ec)) otp_ = *otp;
        if (auto seep = prefs::Get("Provision.SeepromPath"); seep && !seep->empty() && std::filesystem::exists(*seep, ec)) {
            seeprom_ = *seep;
            provision::Region r = provision::Region::USA;
            if (provision::DetectSeepromRegion(seeprom_, r)) {
                region_->setCurrentIndex(int(r));
                RefreshVersions();
                if (!ver.empty()) SelectVersion(ver);
            }
        }
        loading_ = false;
        RefreshIdentity();
    }

    void SaveFields() {
        if (loading_) return;
        prefs::Set("Provision.Region", std::to_string(region_->currentIndex()));
        const int v = version_->currentIndex();
        if (v >= 0 && size_t(v) < versions_.size()) prefs::Set("Provision.Version", versions_[size_t(v)].id);
        auto store = [](const QString& val, const char* key) {
            if (val.isEmpty()) prefs::Remove(key); else prefs::Set(key, val.toStdString());
        };
        store(common_->text(), "Provision.KeyCommon");
        store(vwii_->text(), "Provision.KeyVwiiCommon");
        store(starbuck_->text(), "Provision.KeyStarbuck");
        store(espresso_->text(), "Provision.KeyEspresso");
        store(vwiiAncast_->text(), "Provision.KeyVwiiAncast");
        store(ssl_->text(), "Provision.KeySslRsa");
        store(Str(otp_), "Provision.OtpPath");
        store(Str(seeprom_), "Provision.SeepromPath");
    }

    void RefreshIdentity() {
        const bool running = running_->load(), haveOtp = !otp_.empty(), haveSeep = !seeprom_.empty();
        region_->setEnabled(!running && !haveSeep);
        clearIdentity_->setEnabled(!running && (haveOtp || haveSeep));
        QPalette pal = identity_->palette();
        QColor colour = palette().color(QPalette::WindowText);
        if (haveOtp && haveSeep) identity_->setText("Imported");
        else if (haveOtp || haveSeep) { identity_->setText(haveOtp ? "Choose seeprom.bin" : "Choose otp.bin"); colour = DarkPalette(palette()) ? QColor("#ffbf66") : QColor("#974200"); }
        else { identity_->setText("New Console"); colour.setAlphaF(0.74f); }
        pal.setColor(QPalette::WindowText, colour);
        identity_->setPalette(pal);
    }

    void SetInputsEnabled(bool en) {
        region_->setEnabled(en && seeprom_.empty());
        version_->setEnabled(en);
        importIdentity_->setEnabled(en);
        importKeys_->setEnabled(en);
        clearIdentity_->setEnabled(en && (!otp_.empty() || !seeprom_.empty()));
        for (QLineEdit* f : {common_, vwii_, starbuck_, espresso_, vwiiAncast_, ssl_}) f->setEnabled(en);
        start_->setEnabled(en);
        start_->setVisible(en);
        cancel_->setEnabled(true);
        progressBox_->setVisible(!en);
    }

    void UpdateProgress(double fraction) {
        if (cancel_flag_->load()) return;
        progress_->setValue(int(fraction * 1000));
        percent_->setText(QString("%1%").arg(int(fraction * 100 + 0.5)));
        stage_->setText(fraction < 0.06 ? "Preparing Download" : fraction < 0.87 ? "Downloading System Software" : "Installing System Software");
        progress_->setAccessibleName(stage_->text());
    }

public:
    void ApplyIdentityFiles(const QStringList& files) {
        for (const QString& file : files) {
            const std::string p = file.toStdString();
            std::ifstream f(p, std::ios::binary | std::ios::ate);
            if (!f) continue;
            const auto size = f.tellg();
            f.seekg(0);
            if (size == 0x400) {
                uint8_t otp[0x400]{};
                f.read(reinterpret_cast<char*>(otp), 0x400);
                otp_ = p;
                std::array<uint8_t, 16> k{};
                auto fill = [&](QLineEdit* field, size_t at) {
                    if (!field->text().isEmpty()) return;
                    std::memcpy(k.data(), &otp[at], 16);
                    field->setText(Str(provision::ToHex16(k)));
                };
                fill(starbuck_, 0x090);
                fill(common_, 0x0E0);
                fill(vwii_, 0x0D0);
                fill(ssl_, 0x120);
            } else if (size == 0x200) {
                seeprom_ = p;
                provision::Region r = provision::Region::USA;
                if (provision::DetectSeepromRegion(p, r)) { region_->setCurrentIndex(int(r)); RefreshVersions(); }
            } else {
                ShowAlert("Unrecognized file", "Choose otp.bin (1024 bytes) and/or seeprom.bin (512 bytes).");
            }
        }
        // The other file beside the one chosen, when only one was.
        std::error_code ec;
        if (!otp_.empty() && seeprom_.empty()) {
            const auto sib = std::filesystem::path(otp_).parent_path() / "seeprom.bin";
            if (std::filesystem::exists(sib, ec) && std::filesystem::file_size(sib, ec) == 0x200) {
                seeprom_ = sib.string();
                provision::Region r = provision::Region::USA;
                if (provision::DetectSeepromRegion(seeprom_, r)) { region_->setCurrentIndex(int(r)); RefreshVersions(); }
            }
        } else if (!seeprom_.empty() && otp_.empty()) {
            const auto sib = std::filesystem::path(seeprom_).parent_path() / "otp.bin";
            if (std::filesystem::exists(sib, ec) && std::filesystem::file_size(sib, ec) == 0x400) {
                ApplyIdentityFiles({Str(sib.string())});
                return;
            }
        }
        RefreshIdentity();
        SaveFields();
    }
private:

    void ClearError() {
        if (!invalid_) return;
        invalid_->setAccessibleDescription({});
        invalid_ = nullptr;
        stage_->clear();
    }

    void Start() {
        if (running_->load()) return;
        SaveFields();
        provision::ProvisionOptions opts;
        opts.region = provision::Region(region_->currentIndex());
        const int v = version_->currentIndex();
        opts.versionId = (v >= 0 && size_t(v) < versions_.size()) ? versions_[size_t(v)].id : "latest";
        opts.outputRoot = target_;
        opts.systemSubdir = "system.staging";
        opts.otpPath = otp_;
        opts.seepromPath = seeprom_;
        if (opts.outputRoot.empty()) { ShowAlert("Missing install location", "There is no folder for the console’s files."); return; }
        if (opts.otpPath.empty() != opts.seepromPath.empty()) { ShowAlert("Incomplete online identity", "Choose otp.bin and seeprom.bin or click Clear."); return; }
        ClearError();
        // Validate in visual order. Keep the action and the first error visible together.
        auto read = [this](QLineEdit* field, auto& key, bool& present) {
            present = provision::ParseHex16(field->text().toStdString(), key);
            if (present || (field == vwiiAncast_ && field->text().isEmpty())) return true;
            stage_->setText(field->accessibleName() + " needs 32 hex digits.");
            field->setAccessibleDescription(stage_->text());
            field->setFocus();
            field->selectAll();
            scroll_->ensureWidgetVisible(field);
            invalid_ = field;
            return false;
        };
        auto& keys = opts.keys;
        if (!read(common_, keys.commonKey, keys.hasCommon) ||
            !read(vwii_, keys.vwiiCommonKey, keys.hasVwiiCommon) ||
            !read(starbuck_, keys.starbuckAncastKey, keys.hasStarbuck) ||
            !read(espresso_, keys.espressoAncastKey, keys.hasEspresso) ||
            !read(vwiiAncast_, keys.vwiiAncastKey, keys.hasVwiiAncast) ||
            !read(ssl_, keys.sslRsaKey, keys.hasSslRsa)) return;

        std::error_code ec;
        std::filesystem::create_directories(opts.outputRoot, ec);
        std::filesystem::remove_all(std::filesystem::path(opts.outputRoot) / opts.systemSubdir, ec);
        if (ec) { ShowAlert("Couldn’t prepare the download", ec.message()); return; }
        if (worker_.joinable()) worker_.join();
        cancel_flag_->store(false);
        running_->store(true);
        completed_ = false;
        SetInputsEnabled(false);
        UpdateProgress(0);
        std::printf("[INSTALL] downloading %s into %s\n", opts.versionId.c_str(), opts.outputRoot.c_str());

        QPointer<Downloader> self(this);
        auto cancel = cancel_flag_;
        auto running = running_;
        worker_ = std::thread([self, opts, cancel, running] {
            std::string err;
            const bool ok = provision::ProvisionFromNus(opts, err, cancel.get(), [self](const provision::Progress& p) {
                const double frac = p.fraction;
                QMetaObject::invokeMethod(qApp, [self, frac] { if (self) self->UpdateProgress(frac); }, Qt::QueuedConnection);
            });
            QMetaObject::invokeMethod(qApp, [self, ok, err, folder = opts.outputRoot, cancel, running] {
                running->store(false);
                if (self) self->Finished(ok && !cancel->load(), cancel->load(), err, folder);
            }, Qt::QueuedConnection);
        });
    }

    void Finished(bool ok, bool cancelled, const std::string& err, const std::string& folder) {
        std::printf("[INSTALL] %s%s%s\n", ok ? "done" : cancelled ? "cancelled" : "failed: ", ok || cancelled ? "" : err.c_str(), "");
        if (ok) {
            completed_ = true;
            completedFolder_ = folder;
            UpdateProgress(1);
            cancel_->setEnabled(false);
            if (modal_) {
                if (auto ec = InstallSystem(folder)) {
                    completed_ = false;
                    stage_->setText("Installation Failed");
                    SetInputsEnabled(true);
                    ShowAlert("Couldn’t install system software", ec.message());
                    return;
                }
                accept();
            } else if (ui_) {
                QMessageBox box(this);
                box.setIcon(QMessageBox::Information);
                box.setWindowTitle("Install System Software");
                box.setText("System software ready");
                box.setInformativeText("Restart to use the new system. Your current system and saves will stay in the Previous System folder.");
                QPushButton* now = box.addButton("Restart Now", QMessageBox::AcceptRole);
                box.addButton(QMessageBox::Cancel);
                box.setDefaultButton(now);
                box.exec();
                if (box.clickedButton() == now) {
                    ui_->applyStagedSystem = true;
                    ui_->restart = true;
                    ui_->frontend->quit.store(true);
                } else {
                    std::error_code ec;
                    std::filesystem::remove_all(std::filesystem::path(folder) / "system.staging", ec);
                }
                SetInputsEnabled(true);
                stage_->clear();
                close();
            }
            return;
        }
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(folder) / "system.staging", ec);
        stage_->setText(cancelled ? "Cancelled" : "Download Failed");
        SetInputsEnabled(true);
        if (!cancelled) ShowAlert("Download failed", err);
    }

    void CancelOrClose() {
        if (running_->load()) {
            cancel_flag_->store(true);
            stage_->setText("Cancelling…");
            cancel_->setEnabled(false);
            return;
        }
        if (modal_) QDialog::reject();
        else close();
    }

    QLineEdit* invalid_ = nullptr;
    QScrollArea* scroll_;
    Ui* ui_;
    bool modal_;
    bool loading_ = false;
    bool completed_ = false;
    std::string completedFolder_, target_, otp_, seeprom_;
    std::vector<provision::FirmwareOption> versions_;
    std::shared_ptr<std::atomic<bool>> running_ = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> cancel_flag_ = std::make_shared<std::atomic<bool>>(false);
    std::thread worker_;
    QComboBox *region_, *version_;
    QLineEdit *common_, *vwii_, *starbuck_, *espresso_, *vwiiAncast_, *ssl_;
    QPushButton *importKeys_, *clearIdentity_, *importIdentity_, *cancel_, *start_;
    QLabel *identity_, *stage_, *percent_;
    QProgressBar* progress_;
    QWidget* progressBox_;
};

Downloader* g_downloader = nullptr;

} // namespace

void DropDownloader() { delete g_downloader; g_downloader = nullptr; }

// The control pipe's uikeys: the open installer's "Import keys…" with a file.
bool ImportKeysFile(const std::string& paths) {
    auto* d = static_cast<Downloader*>(qobject_cast<QDialog*>(FindWidget("installWindow")));
    if (!d) return false;
    // keys.txt, and otp.bin and seeprom.bin when given (paths without spaces).
    QStringList identity;
    for (const QString& path : QString::fromStdString(paths).split(' ', Qt::SkipEmptyParts)) {
        if (path.endsWith(".txt")) d->ImportKeys(path.toStdString()); else identity << path;
    }
    if (!identity.isEmpty()) d->ApplyIdentityFiles(identity);
    return true;
}

} // namespace app::gui

namespace app {

void ShowDownloader(Ui& ui) {
    using gui::g_downloader;
    if (!g_downloader || (!g_downloader->isVisible() && !g_downloader->Running())) {
        delete g_downloader;
        g_downloader = new gui::Downloader(&ui, false);
        if (QWidget* mw = gui::MainWindow())
            g_downloader->move(mw->frameGeometry().center() - g_downloader->rect().center());
    }
    g_downloader->SetUi(&ui);
    g_downloader->SetTarget(ui.dataFolder);
    g_downloader->show();
    g_downloader->raise();
    g_downloader->activateWindow();
}

bool RunSetup(std::string& folder) {
    gui::Downloader d(nullptr, true);
    d.SetTarget(folder);
    if (d.exec() == QDialog::Accepted && d.Completed() && !d.CompletedFolder().empty()) {
        folder = d.CompletedFolder();
        return true;
    }
    return false;
}

}
