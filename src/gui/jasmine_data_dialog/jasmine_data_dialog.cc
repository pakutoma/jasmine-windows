#include "gui/jasmine_data_dialog/jasmine_data_dialog.h"

#include <QApplication>
#include <QDir>
#include <QFileDialog>
#include <QFont>
#include <QFrame>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QIcon>
#include <QLocale>
#include <QMessageBox>
#include <QMetaObject>
#include <QPixmap>
#include <QVBoxLayout>
#include <cmath>
#include <filesystem>
#include <string>

#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"

namespace mozc::gui::jasmine_data {
namespace {

QString FormatDuration(double seconds, bool is_ja) {
  if (!std::isfinite(seconds) || seconds < 0.0 || seconds > 86400.0 * 7) {
    return QString();
  }
  int total_sec = static_cast<int>(std::round(seconds));
  int hours = total_sec / 3600;
  int mins = (total_sec % 3600) / 60;
  int secs = total_sec % 60;
  if (is_ja) {
    if (hours > 0) {
      return QString::fromStdString(
          absl::StrFormat("残り約 %d時間%d分", hours, mins));
    }
    if (mins > 0) {
      return QString::fromStdString(
          absl::StrFormat("残り約 %d分%02d秒", mins, secs));
    }
    return QString::fromStdString(absl::StrFormat("残り約 %d秒", secs));
  }
  if (hours > 0) {
    return QString::fromStdString(absl::StrFormat("~%dh %dm left", hours, mins));
  }
  if (mins > 0) {
    return QString::fromStdString(absl::StrFormat("~%dm %02ds left", mins, secs));
  }
  return QString::fromStdString(absl::StrFormat("~%ds left", secs));
}

std::string JoinWinPath(const std::string& base, const std::string& child) {
  if (base.empty()) return child;
  char back = base.back();
  if (back == '\\' || back == '/') return base + child;
  return base + "\\" + child;
}

}  // namespace

JasmineDataDialog::JasmineDataDialog(bool from_installer, QWidget* parent)
    : QDialog(parent),
      is_ja_(QLocale::system().language() == QLocale::Japanese),
      from_installer_(from_installer),
      tiers_(GetSupportedTiers()) {
  BuildUi();
  RefreshStatus();
}

JasmineDataDialog::~JasmineDataDialog() {
  cancel_requested_.store(true, std::memory_order_relaxed);
  JoinWorkerIfNeeded();
}

QString JasmineDataDialog::Tr(const char* ja, const char* en) const {
  return QString::fromUtf8(is_ja_ ? ja : en);
}

void JasmineDataDialog::BuildUi() {
  setWindowTitle(Tr("Jasmine 変換データ セットアップ",
                    "Jasmine Conversion Data Setup"));
  setWindowIcon(QIcon(":/jasmine_logo.png"));
  setWindowFlags(windowFlags() & ~Qt::WindowContextHelpButtonHint);
  setMinimumWidth(600);

  auto* root = new QVBoxLayout(this);
  root->setContentsMargins(18, 16, 18, 16);
  root->setSpacing(12);

  // Header row with Jasmine logo + title/subtitle.
  auto* header_row = new QHBoxLayout();
  header_row->setSpacing(12);

  auto* icon_label = new QLabel(this);
  QPixmap logo(":/jasmine_logo.png");
  if (!logo.isNull()) {
    icon_label->setPixmap(
        logo.scaled(48, 48, Qt::KeepAspectRatio, Qt::SmoothTransformation));
  }
  icon_label->setFixedSize(48, 48);
  header_row->addWidget(icon_label, 0, Qt::AlignTop);

  auto* title_col = new QVBoxLayout();
  title_col->setSpacing(4);
  auto* title_label = new QLabel(
      Tr("Jasmine 変換データのダウンロード・管理",
         "Download & Manage Jasmine Conversion Data"),
      this);
  QFont title_font = title_label->font();
  title_font.setPointSize(title_font.pointSize() + 3);
  title_font.setBold(true);
  title_label->setFont(title_font);
  title_col->addWidget(title_label);

  QString intro =
      from_installer_
          ? Tr("Jasmine 本体のインストールが完了しました。使用する変換データ"
               "パックを選択してダウンロードしてください。",
               "Jasmine installation finished. Select a conversion data "
               "pack to download.")
          : Tr("Hugging Faceから変換データパック（1GB / 5GB / 10GB）をダウン"
               "ロードします。途中で中断しても続きから再開されます。",
               "Download a conversion data pack (1GB / 5GB / 10GB) from "
               "Hugging Face. Interrupted downloads resume automatically.");
  auto* subtitle_label = new QLabel(intro, this);
  subtitle_label->setWordWrap(true);
  title_col->addWidget(subtitle_label);
  header_row->addLayout(title_col, 1);
  root->addLayout(header_row);

  // Current status banner.
  status_banner_label_ = new QLabel(this);
  status_banner_label_->setWordWrap(true);
  status_banner_label_->setFrameShape(QFrame::StyledPanel);
  status_banner_label_->setContentsMargins(10, 8, 10, 8);
  status_banner_label_->setStyleSheet(
      "QLabel { background-color: palette(alternate-base); "
      "border: 1px solid palette(mid); border-radius: 4px; padding: 8px; }");
  root->addWidget(status_banner_label_);

  // Tier selection group.
  auto* tier_box = new QGroupBox(
      Tr("変換データパックを選択", "Select Conversion Data Pack"), this);
  auto* tier_layout = new QVBoxLayout(tier_box);
  tier_layout->setSpacing(10);

  tier_group_ = new QButtonGroup(this);
  int default_index = 1;  // 5GB recommended
  for (size_t i = 0; i < tiers_.size(); ++i) {
    const auto& t = tiers_[i];
    if (t.recommended) default_index = static_cast<int>(i);

    auto* item_col = new QVBoxLayout();
    item_col->setSpacing(2);

    auto* top_row = new QHBoxLayout();
    auto* radio =
        new QRadioButton(QString::fromUtf8(is_ja_ ? t.label_ja.c_str()
                                                  : t.label_en.c_str()),
                         tier_box);
    QFont rf = radio->font();
    rf.setBold(true);
    radio->setFont(rf);
    tier_group_->addButton(radio, static_cast<int>(i));
    top_row->addWidget(radio);

    auto* badge = new QLabel(tier_box);
    badge->setStyleSheet(
        "QLabel { color: #1b5e20; font-weight: bold; padding-left: 6px; }");
    top_row->addWidget(badge);
    top_row->addStretch(1);
    item_col->addLayout(top_row);

    auto* desc =
        new QLabel(QString::fromUtf8(is_ja_ ? t.description_ja.c_str()
                                            : t.description_en.c_str()),
                   tier_box);
    desc->setWordWrap(true);
    desc->setContentsMargins(24, 0, 0, 0);
    desc->setStyleSheet("QLabel { color: palette(dark); }");
    item_col->addWidget(desc);

    tier_layout->addLayout(item_col);
    tier_radios_.push_back(radio);
    tier_desc_labels_.push_back(desc);
    tier_badge_labels_.push_back(badge);
  }
  if (default_index >= 0 &&
      default_index < static_cast<int>(tier_radios_.size())) {
    tier_radios_[default_index]->setChecked(true);
  }
  connect(tier_group_, &QButtonGroup::idClicked, this,
          &JasmineDataDialog::OnTierSelectionChanged);
  root->addWidget(tier_box);

  // Storage location selector.
  auto* dir_box = new QGroupBox(
      Tr("保存先フォルダ", "Storage Folder"), this);
  auto* dir_col = new QVBoxLayout(dir_box);
  dir_col->setSpacing(6);

  auto* dir_row = new QHBoxLayout();
  base_dir_edit_ =
      new QLineEdit(QString::fromUtf8(GetDefaultPacksRootDir().c_str()),
                    dir_box);
  base_dir_edit_->setReadOnly(true);
  browse_button_ = new QPushButton(Tr("変更...", "Browse..."), dir_box);
  connect(browse_button_, &QPushButton::clicked, this,
          &JasmineDataDialog::OnBrowseBaseDir);
  dir_row->addWidget(base_dir_edit_, 1);
  dir_row->addWidget(browse_button_);
  dir_col->addLayout(dir_row);

  free_space_label_ = new QLabel(dir_box);
  dir_col->addWidget(free_space_label_);
  root->addWidget(dir_box);

  // Progress bar & detail text.
  auto* prog_col = new QVBoxLayout();
  prog_col->setSpacing(4);
  progress_bar_ = new QProgressBar(this);
  progress_bar_->setRange(0, 1000);
  progress_bar_->setValue(0);
  progress_bar_->setTextVisible(true);
  prog_col->addWidget(progress_bar_);

  progress_detail_label_ =
      new QLabel(Tr("待機中", "Ready"), this);
  progress_detail_label_->setWordWrap(true);
  prog_col->addWidget(progress_detail_label_);
  root->addLayout(prog_col);

  // Action buttons.
  auto* btn_row = new QHBoxLayout();
  delete_button_ = new QPushButton(
      Tr("選択パックを削除", "Delete Selected Pack"), this);
  connect(delete_button_, &QPushButton::clicked, this,
          &JasmineDataDialog::OnDeletePackClicked);
  btn_row->addWidget(delete_button_);
  btn_row->addStretch(1);

  cancel_dl_button_ = new QPushButton(Tr("中断", "Pause / Cancel"), this);
  cancel_dl_button_->setEnabled(false);
  connect(cancel_dl_button_, &QPushButton::clicked, this,
          &JasmineDataDialog::OnCancelDownloadClicked);
  btn_row->addWidget(cancel_dl_button_);

  start_button_ = new QPushButton(
      Tr("ダウンロードして適用", "Download & Apply"), this);
  start_button_->setDefault(true);
  connect(start_button_, &QPushButton::clicked, this,
          &JasmineDataDialog::OnStartOrApplyClicked);
  btn_row->addWidget(start_button_);

  close_button_ = new QPushButton(
      from_installer_ ? Tr("あとで設定する", "Skip for Now")
                      : Tr("閉じる", "Close"),
      this);
  connect(close_button_, &QPushButton::clicked, this,
          &JasmineDataDialog::OnCloseClicked);
  btn_row->addWidget(close_button_);
  root->addLayout(btn_row);
}

std::string JasmineDataDialog::SelectedTierId() const {
  int id = tier_group_->checkedId();
  if (id < 0 || id >= static_cast<int>(tiers_.size())) return "5GB";
  return tiers_[id].id;
}

std::string JasmineDataDialog::SelectedPackDir() const {
  return JoinWinPath(base_dir_edit_->text().toUtf8().toStdString(),
                     SelectedTierId());
}

void JasmineDataDialog::RefreshStatus() {
  InstalledConfig cur = ReadInstalledConfig();
  if (cur.is_valid) {
    QString tier_disp =
        cur.detected_tier.empty()
            ? Tr("カスタム", "Custom")
            : QString::fromUtf8(cur.detected_tier.c_str());
    status_banner_label_->setText(
        Tr("現在の設定: %1 パック適用中\nフォルダ: %2",
           "Active pack: %1\nFolder: %2")
            .arg(tier_disp, QString::fromUtf8(cur.data_dir.c_str())));
  } else {
    status_banner_label_->setText(
        Tr("現在の設定: Jasmine 変換データ未導入（拡張辞書のみで動作中）",
           "Active pack: None (running with extended Mozc dictionary only)"));
  }

  std::string base_dir = base_dir_edit_->text().toUtf8().toStdString();
  for (size_t i = 0; i < tiers_.size(); ++i) {
    std::string pdir = JoinWinPath(base_dir, tiers_[i].id);
    bool complete = IsPackDirectoryComplete(pdir);
    bool active =
        cur.is_valid &&
        QString::fromUtf8(cur.data_dir.c_str())
                .compare(QString::fromUtf8(pdir.c_str()), Qt::CaseInsensitive) ==
            0;
    if (active) {
      tier_badge_labels_[i]->setText(Tr("[現在適用中]", "[Active]"));
    } else if (complete) {
      tier_badge_labels_[i]->setText(Tr("[ダウンロード済み]", "[Downloaded]"));
    } else {
      tier_badge_labels_[i]->setText(QString());
    }
  }

  UpdateFreeSpaceLabel();
  UpdateButtonsState();
}

void JasmineDataDialog::UpdateFreeSpaceLabel() {
  int id = tier_group_->checkedId();
  uint64_t need_bytes = (id >= 0 && id < static_cast<int>(tiers_.size()))
                            ? tiers_[id].approx_bytes
                            : 0;
  std::string pack_dir = SelectedPackDir();
  uint64_t existing_bytes = GetDirectoryFilesTotalBytes(pack_dir);
  uint64_t additional_need =
      (need_bytes > existing_bytes) ? (need_bytes - existing_bytes) : 0;

  auto free_or =
      GetAvailableDiskSpace(base_dir_edit_->text().toUtf8().toStdString());
  if (!free_or.ok()) {
    free_space_label_->setText(
        Tr("空き容量を取得できませんでした。",
           "Unable to query available disk space."));
    free_space_label_->setStyleSheet("QLabel { color: #b71c1c; }");
    return;
  }

  QString free_str = QString::fromUtf8(FormatBytes(*free_or).c_str());
  QString need_str = QString::fromUtf8(FormatBytes(additional_need).c_str());
  if (additional_need > 0 && *free_or < additional_need + 100ULL * 1024 * 1024) {
    free_space_label_->setText(
        Tr("空き容量: %1（空き容量があと %2 必要です。別のドライブを選択して"
           "ください）",
           "Available space: %1 (Needs %2 more free space. Please choose "
           "another drive.)")
            .arg(free_str, need_str));
    free_space_label_->setStyleSheet(
        "QLabel { color: #b71c1c; font-weight: bold; }");
  } else {
    free_space_label_->setText(
        Tr("空き容量: %1（選択パックの追加容量: 約 %2）",
           "Available space: %1 (Additional space for selected pack: ~%2)")
            .arg(free_str, need_str));
    free_space_label_->setStyleSheet("QLabel { color: palette(dark); }");
  }
}

void JasmineDataDialog::UpdateButtonsState() {
  bool busy = downloading_.load(std::memory_order_relaxed);
  for (auto* r : tier_radios_) r->setEnabled(!busy);
  browse_button_->setEnabled(!busy);
  start_button_->setEnabled(!busy);
  cancel_dl_button_->setEnabled(busy);
  close_button_->setEnabled(!busy);

  std::string pdir = SelectedPackDir();
  bool complete = IsPackDirectoryComplete(pdir);
  if (complete) {
    start_button_->setText(
        Tr("適用", "Apply"));
  } else {
    start_button_->setText(
        Tr("ダウンロードして適用", "Download & Apply"));
  }

  std::error_code ec;
  bool dir_exists =
      std::filesystem::exists(std::filesystem::u8path(pdir), ec);
  delete_button_->setEnabled(!busy && dir_exists);
}

void JasmineDataDialog::OnTierSelectionChanged() {
  UpdateFreeSpaceLabel();
  UpdateButtonsState();
}

void JasmineDataDialog::OnBrowseBaseDir() {
  QString chosen = QFileDialog::getExistingDirectory(
      this, Tr("変換データの保存先フォルダを選択", "Select Storage Folder"),
      base_dir_edit_->text(),
      QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
  if (!chosen.isEmpty()) {
    base_dir_edit_->setText(QDir::toNativeSeparators(chosen));
    RefreshStatus();
  }
}

void JasmineDataDialog::OnStartOrApplyClicked() {
  if (downloading_.load(std::memory_order_relaxed)) return;

  std::string tier = SelectedTierId();
  std::string target_dir = SelectedPackDir();

  // If the selected pack is already completely present locally, offer instant
  // switch or full SHA-256 verification/download.
  if (IsPackDirectoryComplete(target_dir)) {
    auto reply = QMessageBox::question(
        this, Tr("パックの適用", "Apply Pack"),
        Tr("%1 パックは既にダウンロード済みです。\nそのまま適用しますか？\n"
           "（「いいえ」を選ぶと Hugging Face と照合して欠損・破損を修復します）",
           "The %1 pack is already downloaded.\nApply it immediately?\n"
           "(Choose No to verify checksums against Hugging Face and repair "
           "any missing files.)")
            .arg(QString::fromUtf8(tier.c_str())),
        QMessageBox::Yes | QMessageBox::No | QMessageBox::Cancel,
        QMessageBox::Yes);
    if (reply == QMessageBox::Cancel) return;
    if (reply == QMessageBox::Yes) {
      auto st = WriteInstalledConfig(target_dir);
      if (!st.ok()) {
        QMessageBox::critical(
            this, Tr("設定エラー", "Configuration Error"),
            QString::fromUtf8(st.ToString().c_str()));
        return;
      }
      ShutdownJasmineServer();
      progress_bar_->setValue(1000);
      progress_detail_label_->setText(
          Tr("%1 パックを適用しました。次回変換から反映されます。",
             "Applied %1 pack. Active on next conversion.")
              .arg(QString::fromUtf8(tier.c_str())));
      RefreshStatus();
      QMessageBox::information(
          this, Tr("適用完了", "Applied"),
          Tr("%1 パックを適用しました。\nJasmine に切り替えてすぐにお使い"
             "いただけます。",
             "Applied %1 pack.\nYou can start using Jasmine right away.")
              .arg(QString::fromUtf8(tier.c_str())));
      if (from_installer_) accept();
      return;
    }
  }

  StartDownloadWorker(tier, target_dir);
}

void JasmineDataDialog::StartDownloadWorker(const std::string& tier_id,
                                            const std::string& target_dir) {
  JoinWorkerIfNeeded();
  downloading_.store(true, std::memory_order_relaxed);
  cancel_requested_.store(false, std::memory_order_relaxed);
  close_after_cancel_ = false;
  progress_bar_->setRange(0, 1000);
  progress_bar_->setValue(0);
  progress_detail_label_->setText(
      Tr("Hugging Face からファイル一覧を取得中...",
         "Fetching file manifest from Hugging Face..."));
  UpdateButtonsState();

  worker_thread_ = std::thread([this, tier_id, target_dir]() {
    auto status = DownloadPack(
        tier_id, target_dir, &cancel_requested_,
        [this](const DownloadProgress& p) {
          QMetaObject::invokeMethod(
              this, [this, p]() { OnWorkerProgress(p); }, Qt::QueuedConnection);
        });

    if (status.ok()) {
      DownloadProgress applying;
      applying.phase = DownloadProgress::Phase::kApplying;
      applying.bytes_completed = 1;
      applying.bytes_total = 1;
      QMetaObject::invokeMethod(
          this, [this, applying]() { OnWorkerProgress(applying); },
          Qt::QueuedConnection);

      status = WriteInstalledConfig(target_dir);
      if (status.ok()) {
        ShutdownJasmineServer();
      }
    }

    bool ok = status.ok();
    bool cancelled = absl::IsCancelled(status);
    QString err = ok ? QString() : QString::fromUtf8(status.ToString().c_str());

    QMetaObject::invokeMethod(
        this,
        [this, ok, cancelled, err, tier_id, target_dir]() {
          OnWorkerFinished(ok, cancelled, err, tier_id, target_dir);
        },
        Qt::QueuedConnection);
  });
}

void JasmineDataDialog::OnWorkerProgress(const DownloadProgress& p) {
  if (p.bytes_total > 0) {
    int permille = static_cast<int>(
        std::min<double>(1000.0, (1000.0 * static_cast<double>(p.bytes_completed)) /
                                     static_cast<double>(p.bytes_total)));
    progress_bar_->setValue(permille);
  }

  QString fname = QString::fromUtf8(p.current_filename.c_str());
  switch (p.phase) {
    case DownloadProgress::Phase::kFetchingManifest:
      progress_detail_label_->setText(
          Tr("Hugging Face からファイル一覧とチェックサムを取得中...",
             "Fetching manifest and checksums from Hugging Face..."));
      break;
    case DownloadProgress::Phase::kCheckingExisting:
      progress_detail_label_->setText(
          Tr("既存ファイルを確認中 (%1/%2): %3",
             "Checking existing files (%1/%2): %3")
              .arg(p.current_file_index)
              .arg(p.total_files)
              .arg(fname));
      break;
    case DownloadProgress::Phase::kDownloading: {
      QString done_s = QString::fromUtf8(FormatBytes(p.bytes_completed).c_str());
      QString total_s = QString::fromUtf8(FormatBytes(p.bytes_total).c_str());
      QString extra;
      if (p.speed_bytes_per_sec > 1.0) {
        QString speed_s = QString::fromUtf8(
            FormatBytes(static_cast<uint64_t>(p.speed_bytes_per_sec)).c_str());
        uint64_t rem = (p.bytes_total > p.bytes_completed)
                           ? (p.bytes_total - p.bytes_completed)
                           : 0;
        QString eta_s = FormatDuration(
            static_cast<double>(rem) / p.speed_bytes_per_sec, is_ja_);
        extra = eta_s.isEmpty()
                    ? QString(" (%1/s)").arg(speed_s)
                    : QString(" (%1/s, %2)").arg(speed_s, eta_s);
      }
      progress_detail_label_->setText(
          Tr("ダウンロード中 (%1/%2): %3 — %4 / %5%6",
             "Downloading (%1/%2): %3 — %4 / %5%6")
              .arg(p.current_file_index)
              .arg(p.total_files)
              .arg(fname, done_s, total_s, extra));
      break;
    }
    case DownloadProgress::Phase::kVerifying:
      progress_detail_label_->setText(
          Tr("SHA-256 検証完了 (%1/%2): %3",
             "SHA-256 verified (%1/%2): %3")
              .arg(p.current_file_index)
              .arg(p.total_files)
              .arg(fname));
      break;
    case DownloadProgress::Phase::kApplying:
      progress_bar_->setValue(1000);
      progress_detail_label_->setText(
          Tr("設定を保存して変換サーバーへ反映中...",
             "Saving configuration and reloading conversion server..."));
      break;
    case DownloadProgress::Phase::kCompleted:
      progress_bar_->setValue(1000);
      break;
  }
}

void JasmineDataDialog::OnWorkerFinished(bool ok, bool cancelled,
                                         const QString& error_message,
                                         const std::string& tier_id,
                                         const std::string& target_dir) {
  JoinWorkerIfNeeded();
  downloading_.store(false, std::memory_order_relaxed);
  RefreshStatus();

  if (close_after_cancel_) {
    close_after_cancel_ = false;
    reject();
    return;
  }

  if (ok) {
    progress_bar_->setValue(1000);
    progress_detail_label_->setText(
        Tr("%1 パックのダウンロードと適用が完了しました。",
           "%1 pack downloaded and applied successfully.")
            .arg(QString::fromUtf8(tier_id.c_str())));
    QMessageBox::information(
        this, Tr("セットアップ完了", "Setup Complete"),
        Tr("%1 パックのダウンロード・SHA-256 検証・適用が完了しました。\n"
           "保存先: %2",
           "%1 pack downloaded, verified, and applied.\n"
           "Location: %2")
            .arg(QString::fromUtf8(tier_id.c_str()),
                 QString::fromUtf8(target_dir.c_str())));
    if (from_installer_) {
      accept();
    }
    return;
  }

  if (cancelled) {
    progress_detail_label_->setText(
        Tr("ダウンロードを中断しました（途中まで取得したファイルは保持され、"
           "次回続きから再開されます）。",
           "Download paused/cancelled. Partial files are kept and will resume "
           "automatically."));
    return;
  }

  progress_detail_label_->setText(
      Tr("エラー: %1", "Error: %1").arg(error_message));
  QMessageBox::critical(
      this, Tr("ダウンロードエラー", "Download Error"),
      Tr("変換データのダウンロードに失敗しました。\n\n詳細:\n%1\n\n"
         "途中までダウンロードしたファイルは保持されているため、再度実行すると"
         "続きから再開できます。",
         "Failed to download conversion data.\n\nDetails:\n%1\n\n"
         "Partial files are preserved and will resume when you retry.")
          .arg(error_message));
}

void JasmineDataDialog::OnCancelDownloadClicked() {
  if (!downloading_.load(std::memory_order_relaxed)) return;
  cancel_requested_.store(true, std::memory_order_relaxed);
  cancel_dl_button_->setEnabled(false);
  progress_detail_label_->setText(
      Tr("中断しています...", "Cancelling..."));
}

void JasmineDataDialog::OnDeletePackClicked() {
  if (downloading_.load(std::memory_order_relaxed)) return;
  std::string tier = SelectedTierId();
  std::string pdir = SelectedPackDir();
  auto reply = QMessageBox::warning(
      this, Tr("パックの削除確認", "Confirm Pack Deletion"),
      Tr("%1 パックのローカルファイルをすべて削除しますか？\n\n対象フォルダ:\n%2",
         "Delete all local files for the %1 pack?\n\nFolder:\n%2")
          .arg(QString::fromUtf8(tier.c_str()),
               QString::fromUtf8(pdir.c_str())),
      QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
  if (reply != QMessageBox::Yes) return;

  auto st = DeletePackDirectory(pdir);
  if (!st.ok()) {
    QMessageBox::critical(this, Tr("削除エラー", "Delete Error"),
                          QString::fromUtf8(st.ToString().c_str()));
  } else {
    progress_bar_->setValue(0);
    progress_detail_label_->setText(
        Tr("%1 パックを削除しました。", "Deleted %1 pack.")
            .arg(QString::fromUtf8(tier.c_str())));
  }
  RefreshStatus();
}

void JasmineDataDialog::OnCloseClicked() {
  if (downloading_.load(std::memory_order_relaxed)) return;
  reject();
}

void JasmineDataDialog::closeEvent(QCloseEvent* event) {
  if (!downloading_.load(std::memory_order_relaxed)) {
    event->accept();
    return;
  }
  auto reply = QMessageBox::question(
      this, Tr("ダウンロードの中断確認", "Confirm Cancel"),
      Tr("ダウンロードを実行中です。中断してウィンドウを閉じますか？\n"
         "（途中まで取得したファイルは保持され、次回続きから再開されます）",
         "A download is in progress. Pause and close this window?\n"
         "(Partial files are kept and will resume next time.)"),
      QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
  if (reply != QMessageBox::Yes) {
    event->ignore();
    return;
  }
  close_after_cancel_ = true;
  OnCancelDownloadClicked();
  event->ignore();
}

void JasmineDataDialog::JoinWorkerIfNeeded() {
  if (worker_thread_.joinable()) {
    worker_thread_.join();
  }
}

}  // namespace mozc::gui::jasmine_data
