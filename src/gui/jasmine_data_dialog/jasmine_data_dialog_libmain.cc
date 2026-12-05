#include <string>

#include "absl/flags/flag.h"
#include "absl/log/log.h"
#include "base/system_util.h"
#include "gui/base/singleton_window_helper.h"
#include "gui/base/util.h"
#include "gui/jasmine_data_dialog/jasmine_data_dialog.h"
#include "gui/jasmine_data_dialog/jasmine_downloader.h"

ABSL_FLAG(bool, from_installer, false,
          "Launched automatically by the installer; skips dialog if a valid "
          "Jasmine conversion pack is already installed.");

int RunJasmineDataDialog(int argc, char *argv[]) {
  const bool from_installer = absl::GetFlag(FLAGS_from_installer);
  if (from_installer) {
    const auto cfg = mozc::gui::jasmine_data::ReadInstalledConfig();
    if (cfg.is_valid) {
      LOG(INFO) << "Jasmine conversion pack already installed at "
                << cfg.data_dir << "; skipping installer setup dialog.";
      return 0;
    }
  }

  Q_INIT_RESOURCE(qrc_jasmine_data_dialog);
  mozc::SystemUtil::DisableIME();

  auto app = mozc::gui::GuiUtil::InitQt(argc, argv);

  std::string name = "jasmine_data_dialog.";
  name += mozc::SystemUtil::GetDesktopNameAsString();
  mozc::gui::SingletonWindowHelper window_helper(name);

  if (window_helper.FindPreviousWindow()) {
    window_helper.ActivatePreviousWindow();
    return 0;
  }

  mozc::gui::jasmine_data::JasmineDataDialog dialog(from_installer);
  dialog.show();
  dialog.raise();
  dialog.activateWindow();
  return app->exec();
}
