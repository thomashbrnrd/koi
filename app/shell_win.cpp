// Windows: the window, its page shown by WebView2, and a few services. The manifest (windows/koi.manifest) makes every char* UTF-8.
#define NOMINMAX
#include <windows.h>
// The others need it first
#include <mmsystem.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <unknwn.h>
#include <urlmon.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Gaming.Input.h>
#include <wrl.h>

#include <filesystem>
#include <memory>

#include "WebView2.h"
#include "shell.h"

namespace fs = std::filesystem;
using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using winrt::Windows::Gaming::Input::RawGameController;

static const wchar_t* const origin = L"https://koi.invalid/";  // answered here, never on the network
static shell::Page page;
static HWND window;
static ComPtr<ICoreWebView2Environment> environment;
static ComPtr<ICoreWebView2Controller> controller;
static ComPtr<ICoreWebView2> web;

static std::wstring wide(const std::string& text) {
  std::wstring out(MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0), 0);
  MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), out.data(), int(out.size()));
  return out;
}

static std::string narrow(const std::wstring& text) {
  std::string out(WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr), 0);
  WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), out.data(), int(out.size()), nullptr, nullptr);
  return out;
}

static std::string taken(wchar_t* text) {  // from a call that leaves it to us to free
  const std::string out = text ? narrow(text) : "";
  CoTaskMemFree(text);
  return out;
}

static HRESULT answer(ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* asked) {
  ComPtr<ICoreWebView2WebResourceRequest> request;
  asked->get_Request(&request);
  wchar_t* address = nullptr;
  request->get_Uri(&address);
  std::string path = taken(address).substr(wcslen(origin) - 1);
  path = path.substr(0, path.find_first_of("?#"));
  const auto data = page.file(path);
  const std::map<std::string, const wchar_t*> types = {
      {".html", L"text/html; charset=utf-8"}, {".css", L"text/css"}, {".js", L"text/javascript"}, {".jpg", L"image/jpeg"}};
  const auto type = types.find(fs::path(path).extension().string());
  ComPtr<IStream> stream;
  if (data) stream.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(data->data()), UINT(data->size())));
  const std::wstring headers =
      std::wstring(L"Cache-Control: no-store\r\nContent-Type: ") + (type == types.end() ? L"application/octet-stream" : type->second);
  ComPtr<ICoreWebView2WebResourceResponse> response;
  environment->CreateWebResourceResponse(stream.Get(), data ? 200 : 404, data ? L"OK" : L"Not Found", headers.c_str(), &response);
  return asked->put_Response(response.Get());
}

static void fit() {
  RECT all;
  GetClientRect(window, &all);
  if (controller) controller->put_Bounds(all);
}

static HRESULT show_page(HRESULT result, ICoreWebView2Controller* made) {
  if (!made) {
    MessageBoxA(
        window,
        "Koï needs Microsoft Edge WebView2, which comes with Windows 10 and 11. Install it from microsoft.com, then open Koï again.", "Koï",
        MB_ICONERROR);
    shell::quit();
    return result;
  }
  controller = made;
  controller->get_CoreWebView2(&web);
  ComPtr<ICoreWebView2Settings> settings;
  web->get_Settings(&settings);
  settings->put_AreDefaultContextMenusEnabled(FALSE);
  settings->put_IsStatusBarEnabled(FALSE);
  settings->put_IsZoomControlEnabled(FALSE);
  web->AddWebResourceRequestedFilter((std::wstring(origin) + L"*").c_str(), COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
  web->add_WebResourceRequested(Callback<ICoreWebView2WebResourceRequestedEventHandler>(answer).Get(), nullptr);
  web->add_WebMessageReceived(
      Callback<ICoreWebView2WebMessageReceivedEventHandler>([](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* sent) {
        wchar_t* text = nullptr;
        if (SUCCEEDED(sent->TryGetWebMessageAsString(&text))) page.message(taken(text));
        return S_OK;
      }).Get(),
      nullptr);
  fit();
  web->Navigate((std::wstring(origin) + L"index.html").c_str());
  return controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
}

static LRESULT CALLBACK handle(HWND it, UINT what, WPARAM first, LPARAM second) {
  switch (what) {
    case WM_SIZE:
      fit();
      return 0;
    case WM_SETFOCUS:
      if (controller) controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
      return 0;
    case WM_GETMINMAXINFO:
      reinterpret_cast<MINMAXINFO*>(second)->ptMinTrackSize = {MulDiv(800, GetDpiForWindow(it), 96), MulDiv(500, GetDpiForWindow(it), 96)};
      return 0;
    case WM_DPICHANGED: {
      const RECT* now = reinterpret_cast<RECT*>(second);
      SetWindowPos(it, nullptr, now->left, now->top, now->right - now->left, now->bottom - now->top, SWP_NOZORDER | SWP_NOACTIVATE);
      return 0;
    }
    case WM_APP:  // on_main
      (*std::unique_ptr<std::function<void()>>(reinterpret_cast<std::function<void()>*>(second)))();
      return 0;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcA(it, what, first, second);
}

void shell::run(const Page& the_page) {
  page = the_page;
  winrt::init_apartment(winrt::apartment_type::single_threaded);
  WNDCLASSA kind = {};
  kind.lpfnWndProc = handle;
  kind.hInstance = GetModuleHandleA(nullptr);
  kind.lpszClassName = "Koi";
  kind.hCursor = LoadCursor(nullptr, IDC_ARROW);
  kind.hIcon = LoadIconA(kind.hInstance, MAKEINTRESOURCEA(1));
  kind.hbrBackground = CreateSolidBrush(RGB(233, 239, 240));  // no white flash before the page
  RegisterClassA(&kind);
  const int dpi = int(GetDpiForSystem());
  window = CreateWindowA("Koi", "Koï", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, MulDiv(1280, dpi, 96), MulDiv(760, dpi, 96),
                         nullptr, nullptr, kind.hInstance, nullptr);
  ShowWindow(window, SW_SHOWDEFAULT);
  const auto changed = [](auto&&, auto&&) { on_main([] { page.pads(); }); };
  RawGameController::RawGameControllerAdded(changed);
  RawGameController::RawGameControllerRemoved(changed);
  CreateCoreWebView2EnvironmentWithOptions(
      nullptr, wide(data() + "/webview").c_str(), nullptr,
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>([](HRESULT result, ICoreWebView2Environment* made) {
        if (!made) return show_page(result, nullptr);
        environment = made;
        return made->CreateCoreWebView2Controller(window,
                                                  Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(show_page).Get());
      }).Get());
  for (MSG message; GetMessageA(&message, nullptr, 0, 0) > 0;) {
    TranslateMessage(&message);
    DispatchMessageA(&message);
  }
}

void shell::quit() { DestroyWindow(window); }

std::vector<std::string> shell::pads() {
  std::vector<std::string> names;
  for (const auto& one : RawGameController::RawGameControllers()) names.push_back(narrow(std::wstring(one.DisplayName())));
  return names;
}

void shell::script(const std::string& code) { web->ExecuteScript(wide(code).c_str(), nullptr); }

void shell::on_main(std::function<void()> work) {
  PostMessageA(window, WM_APP, 0, reinterpret_cast<LPARAM>(new std::function<void()>(std::move(work))));
}

void shell::set_fullscreen(bool on) {
  static WINDOWPLACEMENT before = {sizeof before};
  const LONG style = GetWindowLongA(window, GWL_STYLE);
  if (on == !(style & WS_OVERLAPPEDWINDOW)) return;
  if (on) {
    GetWindowPlacement(window, &before);
    MONITORINFO screen = {sizeof screen};
    GetMonitorInfoA(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &screen);
    const RECT& all = screen.rcMonitor;
    SetWindowLongA(window, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
    SetWindowPos(window, HWND_TOP, all.left, all.top, all.right - all.left, all.bottom - all.top, SWP_FRAMECHANGED);
  } else {
    SetWindowLongA(window, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
    SetWindowPlacement(window, &before);
    SetWindowPos(window, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
  }
  page.fullscreen(on);
}

void shell::play(const std::string& wave) {
  static std::string sound;  // read while it plays
  PlaySoundA(nullptr, nullptr, 0);
  sound = wave;
  PlaySoundA(sound.data(), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

void shell::name_menu(const std::vector<std::string>&) {}  // no such menu here

void shell::choose_folder(const std::vector<std::string>& words, std::function<void(const std::string&)> chosen) {
  ComPtr<IFileOpenDialog> dialog;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dialog)))) return;
  dialog->SetOptions(FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
  dialog->SetTitle(wide(words[0]).c_str());
  dialog->SetOkButtonLabel(wide(words[1]).c_str());
  ComPtr<IShellItem> folder;
  if (dialog->Show(window) != S_OK || FAILED(dialog->GetResult(&folder))) return;
  wchar_t* path = nullptr;
  if (SUCCEEDED(folder->GetDisplayName(SIGDN_FILESYSPATH, &path))) chosen(taken(path));
}

std::optional<std::string> shell::download(const std::string& address) {
  ComPtr<IStream> stream;
  if (FAILED(URLOpenBlockingStreamA(nullptr, address.c_str(), &stream, 0, nullptr))) return {};
  std::string out;
  char some[65536];
  ULONG got = 0;
  while (SUCCEEDED(stream->Read(some, sizeof some, &got)) && got) out.append(some, got);
  return out;
}

// The engine does not run games here yet: main.cpp says so before it gets to these
void shell::open_game(const std::vector<std::string>&, const std::string&, const std::map<std::string, std::string>&, std::function<void()>,
                      std::function<void(const std::string&)>, std::function<void()> ended) {
  ended();
}
void shell::tell_game(const std::string&) {}
void shell::stop_game() {}
void shell::start(const std::vector<std::string>&, std::function<void(const std::string&)>, std::function<void(int)> ended) { ended(12); }

std::string shell::resources() {
  wchar_t path[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, path, MAX_PATH);
  return narrow(fs::path(path).parent_path().wstring());
}

std::string shell::data() {
  wchar_t* path = nullptr;
  SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path);
  return taken(path) + "/Koi";
}
