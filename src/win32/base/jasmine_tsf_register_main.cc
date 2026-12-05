// Standalone CLI utility to register/unregister Jasmine side-by-side as a
// Windows TSF Text Input Processor using the exact same TsfRegistrar /
// WinSandbox / InstallLayoutOrTip APIs as the official Mozc MSI custom action.

#include <objbase.h>
#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "base/const.h"
#include "base/win32/scoped_com.h"
#include "base/win32/wide_char.h"
#include "base/win32/win_sandbox.h"
#include "win32/base/input_dll.h"
#include "win32/base/tsf_profile.h"
#include "win32/base/tsf_registrar.h"

namespace {

std::wstring JoinWinPath(const std::wstring& dir, const char* file_utf8) {
  std::wstring f = mozc::win32::Utf8ToWide(file_utf8);
  if (dir.empty()) return f;
  if (dir.back() == L'\\' || dir.back() == L'/') return dir + f;
  return dir + L"\\" + f;
}

std::wstring BuildLayoutTipDesc() {
  wchar_t clsid[64] = {};
  wchar_t profile[64] = {};
  if (!::StringFromGUID2(mozc::win32::TsfProfile::GetTextServiceGuid(), clsid,
                         static_cast<int>(std::size(clsid))) ||
      !::StringFromGUID2(mozc::win32::TsfProfile::GetProfileGuid(), profile,
                         static_cast<int>(std::size(profile)))) {
    return L"";
  }
  return std::wstring(L"0x0411:") + clsid + profile;
}

int DoRegister(const std::wstring& install_dir) {
  mozc::ScopedCOMInitializer com;
  const std::wstring tip64 = JoinWinPath(install_dir, mozc::kMozcTIP64);
  const std::wstring tip32 = JoinWinPath(install_dir, mozc::kMozcTIP32);
  const std::wstring server = JoinWinPath(install_dir, mozc::kMozcServerName);
  const std::wstring renderer = JoinWinPath(install_dir, mozc::kMozcRenderer);
  const std::wstring broker = JoinWinPath(install_dir, mozc::kMozcBroker);

  for (const auto& p : {server, renderer, tip64, tip32, broker}) {
    if (std::filesystem::exists(p)) {
      mozc::WinSandbox::EnsureAllApplicationPackagesPermisssion(
          p, mozc::WinSandbox::AppContainerVisibilityType::kProgramFiles);
    }
  }

  HRESULT hr = mozc::win32::TsfRegistrar::RegisterCOMServer(
      tip64.c_str(), static_cast<DWORD>(tip64.length()),
      mozc::win32::COMServerBitness::k64bit);
  if (FAILED(hr)) {
    std::fprintf(stderr, "RegisterCOMServer(64-bit) failed: 0x%08lx\n",
                 static_cast<unsigned long>(hr));
    return 1;
  }

  if (std::filesystem::exists(tip32)) {
    hr = mozc::win32::TsfRegistrar::RegisterCOMServer(
        tip32.c_str(), static_cast<DWORD>(tip32.length()),
        mozc::win32::COMServerBitness::k32bit);
    if (FAILED(hr)) {
      std::fprintf(stderr, "RegisterCOMServer(32-bit) failed: 0x%08lx\n",
                   static_cast<unsigned long>(hr));
      return 1;
    }
  }

  const std::wstring& res_dll =
      std::filesystem::exists(tip32) ? tip32 : tip64;
  hr = mozc::win32::TsfRegistrar::RegisterProfiles(res_dll);
  if (FAILED(hr)) {
    std::fprintf(stderr, "RegisterProfiles failed: 0x%08lx\n",
                 static_cast<unsigned long>(hr));
    return 1;
  }

  hr = mozc::win32::TsfRegistrar::RegisterCategories();
  if (FAILED(hr)) {
    std::fprintf(stderr, "RegisterCategories failed: 0x%08lx\n",
                 static_cast<unsigned long>(hr));
    return 1;
  }

  const std::wstring desc = BuildLayoutTipDesc();
  if (!desc.empty()) {
    ::InstallLayoutOrTip(desc.c_str(), 0);
  }
  std::fprintf(stdout, "Registered Jasmine TSF profile successfully.\n");
  return 0;
}

int DoEnableUser() {
  const std::wstring desc = BuildLayoutTipDesc();
  if (desc.empty()) return 1;
  BOOL ok = ::InstallLayoutOrTip(desc.c_str(), 0);
  std::fprintf(stdout, "InstallLayoutOrTip returned %d\n", ok ? 1 : 0);
  return ok ? 0 : 1;
}

int DoUnregister() {
  mozc::ScopedCOMInitializer com;
  const std::wstring desc = BuildLayoutTipDesc();
  if (!desc.empty()) {
    ::InstallLayoutOrTip(desc.c_str(), ILOT_UNINSTALL);
  }
  mozc::win32::TsfRegistrar::UnregisterCategories();
  mozc::win32::TsfRegistrar::UnregisterProfiles();
  mozc::win32::TsfRegistrar::UnregisterCOMServer(
      mozc::win32::COMServerBitness::k64bit);
  mozc::win32::TsfRegistrar::UnregisterCOMServer(
      mozc::win32::COMServerBitness::k32bit);
  std::fprintf(stdout, "Unregistered Jasmine TSF profile.\n");
  return 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc < 2) {
    std::fprintf(stderr,
                 "Usage:\n"
                 "  jasmine_tsf_register.exe --register <install_dir>\n"
                 "  jasmine_tsf_register.exe --enable-user\n"
                 "  jasmine_tsf_register.exe --unregister\n");
    return 2;
  }
  std::wstring cmd(argv[1]);
  if (cmd == L"--register" && argc >= 3) {
    return DoRegister(argv[2]);
  }
  if (cmd == L"--enable-user") {
    return DoEnableUser();
  }
  if (cmd == L"--unregister") {
    return DoUnregister();
  }
  std::fprintf(stderr, "Unknown arguments.\n");
  return 2;
}
