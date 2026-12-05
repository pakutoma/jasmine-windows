// Copyright 2010-2021, Google Inc.
// All rights reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are
// met:
//
//     * Redistributions of source code must retain the above copyright
// notice, this list of conditions and the following disclaimer.
//     * Redistributions in binary form must reproduce the above
// copyright notice, this list of conditions and the following disclaimer
// in the documentation and/or other materials provided with the
// distribution.
//     * Neither the name of Google Inc. nor the names of its
// contributors may be used to endorse or promote products derived from
// this software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
// "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
// LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
// A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
// OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
// SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
// LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
// DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
// THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
// (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

#include "win32/custom_action/custom_action.h"

// clang-format off
#include <windows.h>
#include <atlbase.h>
#include <exdisp.h>
#include <msiquery.h>
#include <servprov.h>
#include <shldisp.h>
#include <shlobj.h>
#include <userenv.h>
#include <wil/resource.h>
#include <wow64apiset.h>
// clang-format on

#include <cstdarg>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "base/const.h"
#include "base/process.h"
#include "base/system_util.h"
#include "base/url.h"
#include "base/version.h"
#include "base/win32/scoped_com.h"
#include "base/win32/wide_char.h"
#include "base/win32/win_sandbox.h"
#include "base/win32/win_util.h"
#include "client/client.h"
#include "client/client_interface.h"
#include "config/config_handler.h"
#include "renderer/renderer_client.h"
#include "win32/base/input_dll.h"
#include "win32/base/omaha_util.h"
#include "win32/base/tsf_profile.h"
#include "win32/base/tsf_registrar.h"
#include "win32/base/uninstall_helper.h"
#include "win32/cache_service/cache_service_manager.h"
#include "win32/custom_action/resource.h"

#if !defined(NDEBUG)
#include <atlstr.h>
#endif  // !NDEBUG

#ifdef _DEBUG
#define DEBUG_BREAK_FOR_DEBUGGER()                                      \
  ::OutputDebugStringA(                                                 \
      (mozc::Version::GetMozcVersion() + ": " + __FUNCTION__).c_str()); \
  if (::IsDebuggerPresent()) {                                          \
    __debugbreak();                                                     \
  }
#else  // _DEBUG
#define DEBUG_BREAK_FOR_DEBUGGER()
#endif  // _DEBUG

namespace {

using mozc::win32::OmahaUtil;

HMODULE g_module = nullptr;

std::wstring GetMozcComponentPath(const absl::string_view filename) {
  return mozc::win32::Utf8ToWide(
      absl::StrCat(mozc::SystemUtil::GetServerDirectory(), "\\", filename));
}

// Retrieves the value for an installer property.
// Returns an empty string if a property corresponding to |name| is not found or
// error occurs.
std::wstring GetProperty(MSIHANDLE msi, std::wstring_view name) {
  DWORD num_buf = 0;
  // Obtains the size of the property's string, without null termination.
  // Note: |MsiGetProperty()| requires non-null writable buffer.
  std::wstring buf;
  UINT result =
      MsiGetProperty(msi, std::wstring(name).c_str(), buf.data(), &num_buf);
  if (result != ERROR_MORE_DATA) {
    return L"";
  }

  buf.resize(num_buf);
  // add 1 for null termination
  num_buf += 1;
  result =
      MsiGetProperty(msi, std::wstring(name).c_str(), buf.data(), &num_buf);
  if (result != ERROR_SUCCESS) {
    return L"";
  }

  return buf;
}

bool SetProperty(MSIHANDLE msi, const std::wstring_view name,
                 const std::wstring_view value) {
  if (MsiSetProperty(msi, std::wstring(name).c_str(),
                     std::wstring(value).c_str()) != ERROR_SUCCESS) {
    return false;
  }
  return true;
}

std::wstring FormatMessageByResourceId(int resourceID, ...) {
  wchar_t format_message[4096];
  {
    const int length = ::LoadString(g_module, resourceID, format_message,
                                    std::size(format_message));
    if (length <= 0 || std::size(format_message) <= length) {
      return L"";
    }
  }
  va_list va_args = nullptr;
  va_start(va_args, resourceID);

  wchar_t buffer[4096];  // should be less than 64KB.
  // TODO(yukawa): Use message table instead of string table.
  {
    const DWORD num_chars =
        ::FormatMessage(FORMAT_MESSAGE_FROM_STRING, format_message, 0, 0,
                        &buffer[0], std::size(buffer), &va_args);
    va_end(va_args);

    if (num_chars == 0 || num_chars >= std::size(buffer)) {
      return L"";
    }
  }

  return buffer;
}

std::wstring GetVersionHeader() {
  return FormatMessageByResourceId(IDS_FORMAT_VERSION_INFO,
                                   mozc::Version::GetMozcVersionW().c_str());
}

bool WriteOmahaErrorById(int resource_id) {
  wchar_t buffer[4096];
  const int length =
      ::LoadString(g_module, resource_id, buffer, std::size(buffer));
  if (length <= 0 || std::size(buffer) <= length) {
    return false;
  }

  return OmahaUtil::WriteOmahaError(buffer, GetVersionHeader());
}

template <size_t num_elements>
bool WriteOmahaError(const wchar_t (&function)[num_elements], int line) {
#if !defined(NDEBUG)
  ATL::CStringW log;
  log.Format(L"%s: %s; %s(%d)", L"WriteOmahaError: ",
             mozc::Version::GetMozcVersionW().c_str(), function, line);
  ::OutputDebugStringW(log);
#endif  // !defined(NDEBUG)
  const std::wstring& message =
      FormatMessageByResourceId(IDS_FORMAT_FUNCTION_AND_LINE, function, line);
  return OmahaUtil::WriteOmahaError(message, GetVersionHeader());
}

// Compose an error message based on the function name and line number.
// This message will be displayed by Omaha meta installer on the error
// dialog.
#define LOG_ERROR_FOR_OMAHA() WriteOmahaError(_T(__FUNCTION__), __LINE__)

bool IsTokenElevated(HANDLE token) {
  DWORD size = 0;
  TOKEN_ELEVATION_TYPE elevation_type = TokenElevationTypeDefault;
  if (!::GetTokenInformation(token, TokenElevationType, &elevation_type,
                             sizeof(elevation_type), &size)) {
    return true;  // Fail closed.
  }
  if (elevation_type != TokenElevationTypeFull) {
    return false;
  }
  BYTE buffer[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE];
  if (!::GetTokenInformation(token, TokenIntegrityLevel, buffer, sizeof(buffer),
                             &size)) {
    return true;  // Fail closed.
  }
  const auto* label = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buffer);
  const PDWORD rid = ::GetSidSubAuthority(label->Label.Sid, 0);
  if (!rid) {
    return true;
  }
  return *rid > SECURITY_MANDATORY_MEDIUM_RID;
}

// Launches `exe_path` via the interactive desktop shell (explorer.exe) using
// IShellDispatch2::ShellExecute so that the child process inherits the
// logged-in user's unelevated token and environment.
bool LaunchViaDesktopShell(const std::wstring& exe_path,
                           const std::wstring& args,
                           const std::wstring& working_dir) {
  mozc::ScopedCOMInitializer com_initializer;
  const HRESULT com_hr = com_initializer.error_code();
  if (FAILED(com_hr) && com_hr != RPC_E_CHANGED_MODE) {
    return false;
  }

  ATL::CComPtr<IShellWindows> shell_windows;
  HRESULT hr = ::CoCreateInstance(CLSID_ShellWindows, nullptr,
                                  CLSCTX_LOCAL_SERVER,
                                  IID_PPV_ARGS(&shell_windows));
  if (FAILED(hr) || !shell_windows) {
    return false;
  }

  ATL::CComVariant loc(static_cast<LONG>(CSIDL_DESKTOP));
  ATL::CComVariant empty;
  long hwnd = 0;
  ATL::CComPtr<IDispatch> disp;
  hr = shell_windows->FindWindowSW(&loc, &empty, SWC_DESKTOP, &hwnd,
                                   SWFO_NEEDDISPATCH, &disp);
  if (FAILED(hr) || !disp) {
    return false;
  }

  ATL::CComPtr<IServiceProvider> service_provider;
  hr = disp->QueryInterface(IID_PPV_ARGS(&service_provider));
  if (FAILED(hr) || !service_provider) {
    return false;
  }

  ATL::CComPtr<IShellBrowser> shell_browser;
  hr = service_provider->QueryService(SID_STopLevelBrowser,
                                      IID_PPV_ARGS(&shell_browser));
  if (FAILED(hr) || !shell_browser) {
    return false;
  }

  ATL::CComPtr<IShellView> shell_view;
  hr = shell_browser->QueryActiveShellView(&shell_view);
  if (FAILED(hr) || !shell_view) {
    return false;
  }

  ATL::CComPtr<IDispatch> bg_disp;
  hr = shell_view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&bg_disp));
  if (FAILED(hr) || !bg_disp) {
    return false;
  }

  ATL::CComPtr<IShellFolderViewDual> folder_view;
  hr = bg_disp->QueryInterface(IID_PPV_ARGS(&folder_view));
  if (FAILED(hr) || !folder_view) {
    return false;
  }

  ATL::CComPtr<IDispatch> app_disp;
  hr = folder_view->get_Application(&app_disp);
  if (FAILED(hr) || !app_disp) {
    return false;
  }

  ATL::CComPtr<IShellDispatch2> shell_dispatch;
  hr = app_disp->QueryInterface(IID_PPV_ARGS(&shell_dispatch));
  if (FAILED(hr) || !shell_dispatch) {
    return false;
  }

  ATL::CComBSTR bstr_file(exe_path.c_str());
  ATL::CComVariant var_args(args.c_str());
  ATL::CComVariant var_dir(working_dir.c_str());
  ATL::CComVariant var_op(L"open");
  ATL::CComVariant var_show(SW_SHOWNORMAL);
  hr = shell_dispatch->ShellExecute(bstr_file, var_args, var_dir, var_op,
                                    var_show);
  return SUCCEEDED(hr);
}

// Best-effort fallback de-elevation path (e.g. when COM cannot reach the
// desktop shell's IShellWindows): duplicates the interactive shell process's
// unelevated token and creates the child process with that user's environment
// block. Fails closed (skips launch) if the shell token cannot be opened or is
// elevated/service-owned.
bool LaunchViaShellProcessToken(const std::wstring& exe_path,
                                const std::wstring& args,
                                const std::wstring& working_dir) {
  HWND shell_wnd = ::GetShellWindow();
  if (!shell_wnd) {
    return false;
  }
  DWORD shell_pid = 0;
  ::GetWindowThreadProcessId(shell_wnd, &shell_pid);
  if (shell_pid == 0) {
    return false;
  }

  wil::unique_handle shell_proc(
      ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, shell_pid));
  if (!shell_proc) {
    return false;
  }

  wil::unique_handle shell_token;
  if (!::OpenProcessToken(shell_proc.get(), TOKEN_DUPLICATE | TOKEN_QUERY,
                          shell_token.put())) {
    return false;
  }

  bool is_service_user = false;
  if (!mozc::WinUtil::IsServiceUser(shell_token.get(), &is_service_user) ||
      is_service_user) {
    return false;
  }
  if (IsTokenElevated(shell_token.get())) {
    return false;
  }

  wil::unique_handle primary_token;
  if (!::DuplicateTokenEx(
          shell_token.get(),
          TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY |
              TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID,
          nullptr, SecurityImpersonation, TokenPrimary, primary_token.put())) {
    return false;
  }

  LPVOID env_block = nullptr;
  if (!::CreateEnvironmentBlock(&env_block, primary_token.get(), FALSE)) {
    return false;
  }

  std::wstring cmd_line = L"\"" + exe_path + L"\" " + args;
  STARTUPINFOW si = {};
  si.cb = sizeof(si);
  si.lpDesktop = const_cast<wchar_t*>(L"winsta0\\default");
  PROCESS_INFORMATION pi = {};
  const BOOL ok = ::CreateProcessWithTokenW(
      primary_token.get(), LOGON_WITH_PROFILE, exe_path.c_str(),
      cmd_line.data(), CREATE_UNICODE_ENVIRONMENT, env_block,
      working_dir.c_str(), &si, &pi);
  ::DestroyEnvironmentBlock(env_block);
  if (!ok) {
    return false;
  }
  ::CloseHandle(pi.hThread);
  ::CloseHandle(pi.hProcess);
  return true;
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD ul_reason_for_call,
                      LPVOID reserved) {
  switch (ul_reason_for_call) {
    case DLL_PROCESS_ATTACH:
      g_module = module;
      break;
    case DLL_PROCESS_DETACH:
      g_module = nullptr;
      break;
    case DLL_THREAD_ATTACH:
    case DLL_THREAD_DETACH:
      break;
  }

  return TRUE;
}

// [Return='ignore']
UINT __stdcall EnsureAllApplicationPackagesPermisssions(MSIHANDLE msi_handle) {
  DEBUG_BREAK_FOR_DEBUGGER();
  if (!mozc::WinSandbox::EnsureAllApplicationPackagesPermisssion(
          GetMozcComponentPath(mozc::kMozcServerName),
          mozc::WinSandbox::AppContainerVisibilityType::kProgramFiles)) {
    return ERROR_INSTALL_FAILURE;
  }
  if (!mozc::WinSandbox::EnsureAllApplicationPackagesPermisssion(
          GetMozcComponentPath(mozc::kMozcRenderer),
          mozc::WinSandbox::AppContainerVisibilityType::kProgramFiles)) {
    return ERROR_INSTALL_FAILURE;
  }
  if (!mozc::WinSandbox::EnsureAllApplicationPackagesPermisssion(
          GetMozcComponentPath(mozc::kMozcTIP32),
          mozc::WinSandbox::AppContainerVisibilityType::kProgramFiles)) {
    return ERROR_INSTALL_FAILURE;
  }
  if (!mozc::WinSandbox::EnsureAllApplicationPackagesPermisssion(
          GetMozcComponentPath(mozc::kMozcTIP64),
          mozc::WinSandbox::AppContainerVisibilityType::kProgramFiles)) {
    return ERROR_INSTALL_FAILURE;
  }
  return ERROR_SUCCESS;
}

// [Return='ignore']
UINT __stdcall OpenUninstallSurveyPage(MSIHANDLE msi_handle) {
  DEBUG_BREAK_FOR_DEBUGGER();
  mozc::Process::OpenBrowser(
      mozc::url::GetUninstallationSurveyUrl(mozc::Version::GetMozcVersion()));
  return ERROR_SUCCESS;
}

UINT __stdcall ShutdownServer(MSIHANDLE msi_handle) {
  DEBUG_BREAK_FOR_DEBUGGER();
  std::unique_ptr<mozc::client::ClientInterface> server_client(
      mozc::client::ClientFactory::NewClient());
  if (server_client->PingServer()) {
    if (!server_client->Shutdown()) {
      // This is not fatal as Windows Installer can replace executables even
      // when they still are running. Just log error then go ahead.
      LOG_ERROR_FOR_OMAHA();
    }
  }
  std::unique_ptr<mozc::renderer::RendererClient> renderer_client =
      mozc::renderer::RendererClient::Create();
  if (!renderer_client->Shutdown(true)) {
    // This is not fatal as Windows Installer can replace executables even when
    // they are still running. Just log error then go ahead.
    LOG_ERROR_FOR_OMAHA();
  }
  return ERROR_SUCCESS;
}

// [Return='ignore']
UINT __stdcall RestoreUserIMEEnvironment(MSIHANDLE msi_handle) {
  DEBUG_BREAK_FOR_DEBUGGER();
  const bool result =
      mozc::win32::UninstallHelper::RestoreUserIMEEnvironmentMain();
  return result ? ERROR_SUCCESS : ERROR_INSTALL_FAILURE;
}

// [Return='ignore']
// Hides the cancel button on a progress dialog shown by the installer shows.
// Please see the following page for details.
// http://msdn.microsoft.com/en-us/library/aa368791(VS.85).aspx
UINT __stdcall HideCancelButton(MSIHANDLE msi_handle) {
  DEBUG_BREAK_FOR_DEBUGGER();
  PMSIHANDLE record = MsiCreateRecord(2);
  if (!record) {
    return ERROR_INSTALL_FAILURE;
  }
  if ((ERROR_SUCCESS != MsiRecordSetInteger(record, 1, 2) ||
       ERROR_SUCCESS != MsiRecordSetInteger(record, 2, 0))) {
    return ERROR_INSTALL_FAILURE;
  }
  MsiProcessMessage(msi_handle, INSTALLMESSAGE_COMMONDATA, record);
  return ERROR_SUCCESS;
}

UINT __stdcall InitialInstallation(MSIHANDLE msi_handle) {
  DEBUG_BREAK_FOR_DEBUGGER();

  // Write a general error message in case any unexpected error occurs.
  WriteOmahaErrorById(IDS_UNEXPECTED_ERROR);

  return ERROR_SUCCESS;
}

UINT __stdcall InitialInstallationCommit(MSIHANDLE msi_handle) {
  DEBUG_BREAK_FOR_DEBUGGER();

  // Set error code 0, which means success.
  OmahaUtil::ClearOmahaError();
  return ERROR_SUCCESS;
}

UINT __stdcall EnableTipProfile(MSIHANDLE msi_handle) {
  bool is_service = false;
  if (::mozc::WinUtil::IsServiceAccount(&is_service) && is_service) {
    // Do nothing if this is a service account.
    return ERROR_SUCCESS;
  }

  wchar_t clsid[64] = {};
  if (!::StringFromGUID2(::mozc::win32::TsfProfile::GetTextServiceGuid(), clsid,
                         std::size(clsid))) {
    // Do not care about errors.
    return ERROR_SUCCESS;
  }
  wchar_t profile_id[64] = {};
  if (!::StringFromGUID2(::mozc::win32::TsfProfile::GetProfileGuid(),
                         profile_id, std::size(profile_id))) {
    // Do not care about errors.
    return ERROR_SUCCESS;
  }

  // 0x0411 == MAKELANGID(LANG_JAPANESE, SUBLANG_JAPANESE_JAPAN)
  const auto desc = ::mozc::win32::StrCatW(L"0x0411:", clsid, profile_id);

  // Do not care about errors.
  ::InstallLayoutOrTip(desc.c_str(), 0);
  return ERROR_SUCCESS;
}

UINT __stdcall FixupConfigFilePermission(MSIHANDLE msi_handle) {
  bool is_service = false;
  if (::mozc::WinUtil::IsServiceAccount(&is_service) && is_service) {
    // Do nothing if this is a service account.
    return ERROR_SUCCESS;
  }

  // Check the file permission of "config1.db" if exists to ensure that
  // "ALL APPLICATION PACKAGES" have read access to it.
  // See https://github.com/google/mozc/issues/1076 for details.
  ::mozc::config::ConfigHandler::FixupFilePermissionForWindows();

  // Return always ERROR_SUCCESS regardless of the result, as not being able
  // to fixup the permission is not problematic enough to block installation
  // and upgrading.
  return ERROR_SUCCESS;
}

UINT __stdcall SaveCustomActionData(MSIHANDLE msi_handle) {
  DEBUG_BREAK_FOR_DEBUGGER();
  // store the CHANNEL value specified in the command line argument for
  // WriteApValue.
  const std::wstring channel = GetProperty(msi_handle, L"CHANNEL");
  if (!channel.empty()) {
    if (!SetProperty(msi_handle, L"WriteApValue", channel)) {
      LOG_ERROR_FOR_OMAHA();
      return ERROR_INSTALL_FAILURE;
    }
  }

  // store the original ap value for WriteApValueRollback.
  const std::wstring ap_value = OmahaUtil::ReadChannel();
  if (!SetProperty(msi_handle, L"WriteApValueRollback", ap_value.c_str())) {
    LOG_ERROR_FOR_OMAHA();
    return ERROR_INSTALL_FAILURE;
  }

  // store the current settings of the cache service.
  std::wstring backup;
  if (!mozc::CacheServiceManager::BackupStateAsString(&backup)) {
    LOG_ERROR_FOR_OMAHA();
    return ERROR_INSTALL_FAILURE;
  }
  if (!SetProperty(msi_handle, L"RestoreServiceState", backup.c_str())) {
    LOG_ERROR_FOR_OMAHA();
    return ERROR_INSTALL_FAILURE;
  }
  if (!SetProperty(msi_handle, L"RestoreServiceStateRollback",
                   backup.c_str())) {
    LOG_ERROR_FOR_OMAHA();
    return ERROR_INSTALL_FAILURE;
  }
  return ERROR_SUCCESS;
}

// [Return='ignore']
// This function is used for the following CustomActions:
// "RestoreServiceState" and "RestoreServiceStateRollback"
UINT __stdcall RestoreServiceState(MSIHANDLE msi_handle) {
  DEBUG_BREAK_FOR_DEBUGGER();
  const std::wstring& backup = GetProperty(msi_handle, L"CustomActionData");
  if (!mozc::CacheServiceManager::RestoreStateFromString(backup)) {
    return ERROR_INSTALL_FAILURE;
  }

  return ERROR_SUCCESS;
}

// [Return='ignore']
UINT __stdcall StopCacheService(MSIHANDLE msi_handle) {
  DEBUG_BREAK_FOR_DEBUGGER();
  if (!mozc::CacheServiceManager::EnsureServiceStopped()) {
    return ERROR_INSTALL_FAILURE;
  }

  return ERROR_SUCCESS;
}

UINT __stdcall WriteApValue(MSIHANDLE msi_handle) {
  DEBUG_BREAK_FOR_DEBUGGER();
  const std::wstring channel = GetProperty(msi_handle, L"CustomActionData");
  if (channel.empty()) {
    // OK. Does not change ap value when CustomActionData is not found.
    return ERROR_SUCCESS;
  }

  const bool result = OmahaUtil::WriteChannel(channel);
  if (!result) {
    LOG_ERROR_FOR_OMAHA();
    return ERROR_INSTALL_FAILURE;
  }
  return ERROR_SUCCESS;
}

UINT __stdcall WriteApValueRollback(MSIHANDLE msi_handle) {
  DEBUG_BREAK_FOR_DEBUGGER();
  const std::wstring ap_value = GetProperty(msi_handle, L"CustomActionData");
  if (ap_value.empty()) {
    // The ap value did not originally exist so attempt to delete the value.
    if (!OmahaUtil::ClearChannel()) {
      LOG_ERROR_FOR_OMAHA();
      return ERROR_INSTALL_FAILURE;
    }
    return ERROR_SUCCESS;
  }

  // Restore the original ap value.
  if (!OmahaUtil::WriteChannel(ap_value)) {
    LOG_ERROR_FOR_OMAHA();
    return ERROR_INSTALL_FAILURE;
  }
  return ERROR_SUCCESS;
}

UINT __stdcall RegisterTIP(MSIHANDLE msi_handle) {
  DEBUG_BREAK_FOR_DEBUGGER();
  mozc::ScopedCOMInitializer com_initializer;
  HRESULT result = S_OK;

  // Register 64-bit TIP COM server.
  // Unlike 32-bit TIP DLL, which is always x86, the expected 64-bit TIP DLL
  // can be x64 or ARM64X depending on the target environment.
  USHORT process_machine = IMAGE_FILE_MACHINE_UNKNOWN;
  USHORT native_machine = IMAGE_FILE_MACHINE_UNKNOWN;
  result = IsWow64Process2(::GetCurrentProcess(), &process_machine,
                           &native_machine);
  const bool is_arm64_machine =
      SUCCEEDED(result) && native_machine == IMAGE_FILE_MACHINE_ARM64;
  const std::wstring tip64_path = GetMozcComponentPath(
      is_arm64_machine ? mozc::kMozcTIP64X : mozc::kMozcTIP64);

  result = mozc::win32::TsfRegistrar::RegisterCOMServer(
      tip64_path.c_str(), tip64_path.length(),
      mozc::win32::COMServerBitness::k64bit);
  if (FAILED(result)) {
    LOG_ERROR_FOR_OMAHA();
    UnregisterTIP(msi_handle);
    return ERROR_INSTALL_FAILURE;
  }

  // Register 32-bit TIP COM server.
  const std::wstring tip32_path = GetMozcComponentPath(mozc::kMozcTIP32);
  result = mozc::win32::TsfRegistrar::RegisterCOMServer(
      tip32_path.c_str(), tip32_path.length(),
      mozc::win32::COMServerBitness::k32bit);
  if (FAILED(result)) {
    LOG_ERROR_FOR_OMAHA();
    UnregisterTIP(msi_handle);
    return ERROR_INSTALL_FAILURE;
  }

  // Register profiles and categories.
  // The path here is to retrieve Win32 resources such as icon and product name,
  // which does not need to match the native CPU architecture. Here we use
  // 32-bit TIP DLL as it is always installed even on an ARM64 target.
  result = mozc::win32::TsfRegistrar::RegisterProfiles(tip32_path);
  if (FAILED(result)) {
    LOG_ERROR_FOR_OMAHA();
    UnregisterTIP(msi_handle);
    return ERROR_INSTALL_FAILURE;
  }

  result = mozc::win32::TsfRegistrar::RegisterCategories();
  if (FAILED(result)) {
    LOG_ERROR_FOR_OMAHA();
    UnregisterTIP(msi_handle);
    return ERROR_INSTALL_FAILURE;
  }

  return ERROR_SUCCESS;
}

UINT __stdcall RegisterTIPRollback(MSIHANDLE msi_handle) {
  DEBUG_BREAK_FOR_DEBUGGER();
  return UnregisterTIP(msi_handle);
}

// [Return='ignore']
UINT __stdcall UnregisterTIP(MSIHANDLE msi_handle) {
  DEBUG_BREAK_FOR_DEBUGGER();
  mozc::ScopedCOMInitializer com_initializer;

  mozc::win32::TsfRegistrar::UnregisterCategories();
  mozc::win32::TsfRegistrar::UnregisterProfiles();
  mozc::win32::TsfRegistrar::UnregisterCOMServer(
      mozc::win32::COMServerBitness::k64bit);
  mozc::win32::TsfRegistrar::UnregisterCOMServer(
      mozc::win32::COMServerBitness::k32bit);

  return ERROR_SUCCESS;
}

// [Return='ignore']
UINT __stdcall UnregisterTIPRollback(MSIHANDLE msi_handle) {
  DEBUG_BREAK_FOR_DEBUGGER();
  return RegisterTIP(msi_handle);
}

// [Return='ignore']
UINT __stdcall LaunchJasmineDataSetup(MSIHANDLE msi_handle) {
  DEBUG_BREAK_FOR_DEBUGGER();
  bool is_service_process = false;
  if (!mozc::WinUtil::IsServiceProcess(&is_service_process) ||
      is_service_process) {
    return ERROR_SUCCESS;
  }

  std::wstring install_dir = GetProperty(msi_handle, L"JasmineDir");
  if (install_dir.empty()) {
    install_dir = mozc::win32::Utf8ToWide(mozc::SystemUtil::GetServerDirectory());
  }
  while (!install_dir.empty() &&
         (install_dir.back() == L'\\' || install_dir.back() == L'/')) {
    install_dir.pop_back();
  }
  if (install_dir.empty()) {
    return ERROR_SUCCESS;
  }

  const std::wstring tool_path =
      install_dir + L"\\" + mozc::win32::Utf8ToWide(mozc::kMozcTool);
  if (::GetFileAttributesW(tool_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
    return ERROR_SUCCESS;
  }

  const std::wstring args = L"--mode=jasmine_data_dialog --from_installer";
  if (!LaunchViaDesktopShell(tool_path, args, install_dir)) {
    LaunchViaShellProcessToken(tool_path, args, install_dir);
  }
  return ERROR_SUCCESS;
}
