#ifndef MOZC_GUI_JASMINE_DATA_DIALOG_JASMINE_DATA_DIALOG_H_
#define MOZC_GUI_JASMINE_DATA_DIALOG_JASMINE_DATA_DIALOG_H_

#include <QButtonGroup>
#include <QCloseEvent>
#include <QDialog>
#include <QLabel>
#include <QLineEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "gui/jasmine_data_dialog/jasmine_downloader.h"

namespace mozc::gui::jasmine_data {

class JasmineDataDialog : public QDialog {
  Q_OBJECT

 public:
  explicit JasmineDataDialog(bool from_installer, QWidget* parent = nullptr);
  ~JasmineDataDialog() override;

 protected:
  void closeEvent(QCloseEvent* event) override;

 private slots:
  void OnTierSelectionChanged();
  void OnBrowseBaseDir();
  void OnStartOrApplyClicked();
  void OnCancelDownloadClicked();
  void OnDeletePackClicked();
  void OnCloseClicked();

 private:
  void BuildUi();
  void RefreshStatus();
  void UpdateFreeSpaceLabel();
  void UpdateButtonsState();
  void StartDownloadWorker(const std::string& tier_id,
                           const std::string& target_dir);
  void OnWorkerProgress(const DownloadProgress& progress);
  void OnWorkerFinished(bool ok, bool cancelled, const QString& error_message,
                        const std::string& tier_id,
                        const std::string& target_dir);
  void JoinWorkerIfNeeded();

  QString Tr(const char* ja, const char* en) const;
  std::string SelectedTierId() const;
  std::string SelectedPackDir() const;

  bool is_ja_ = true;
  bool from_installer_ = false;
  std::vector<PackTierInfo> tiers_;

  QLabel* status_banner_label_ = nullptr;
  QButtonGroup* tier_group_ = nullptr;
  std::vector<QRadioButton*> tier_radios_;
  std::vector<QLabel*> tier_desc_labels_;
  std::vector<QLabel*> tier_badge_labels_;

  QLineEdit* base_dir_edit_ = nullptr;
  QPushButton* browse_button_ = nullptr;
  QLabel* free_space_label_ = nullptr;

  QProgressBar* progress_bar_ = nullptr;
  QLabel* progress_detail_label_ = nullptr;

  QPushButton* start_button_ = nullptr;
  QPushButton* cancel_dl_button_ = nullptr;
  QPushButton* delete_button_ = nullptr;
  QPushButton* close_button_ = nullptr;

  std::atomic<bool> downloading_{false};
  std::atomic<bool> cancel_requested_{false};
  std::thread worker_thread_;
  bool close_after_cancel_ = false;
};

}  // namespace mozc::gui::jasmine_data

#endif  // MOZC_GUI_JASMINE_DATA_DIALOG_JASMINE_DATA_DIALOG_H_
