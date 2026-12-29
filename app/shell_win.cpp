// Windows: the window, its page shown by WebView2, and a few services. The manifest (windows/koi.manifest) makes every char* UTF-8.
#define NOMINMAX
#include <windows.h>
// The others need it first
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_3.h>
#include <mmsystem.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <unknwn.h>
#include <urlmon.h>
#include <windowsx.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Gaming.Input.h>
#include <wrl.h>

#include <atomic>
#include <filesystem>
#include <memory>
#include <thread>

#include "../engine/hub/nxhost.h"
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
static ComPtr<ICoreWebView2CompositionController> composition;
static ComPtr<ICoreWebView2Controller> controller;
static ComPtr<ICoreWebView2> web;

// The page is drawn over the game, which it shows by being transparent
static ComPtr<ID3D11Device> graphics;
static ComPtr<IDCompositionDevice> compositor;
static ComPtr<IDCompositionTarget> screen;
static ComPtr<IDCompositionVisual> all_of_it, game_visual, page_visual;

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

static std::atomic<uint64_t> wanted;  // the game's size, width << 32 | height

static void fit() {
  RECT all;
  GetClientRect(window, &all);
  if (controller) controller->put_Bounds(all);
  if (all.right > 0 && all.bottom > 0) wanted = uint64_t(all.right) << 32 | uint32_t(all.bottom);
}

static bool prepare_screen() {
  ComPtr<IDXGIDevice> dxgi;
  return SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                     D3D11_SDK_VERSION, &graphics, nullptr, nullptr)) &&
         SUCCEEDED(graphics.As(&dxgi)) && SUCCEEDED(DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&compositor))) &&
         SUCCEEDED(compositor->CreateTargetForHwnd(window, TRUE, &screen)) && SUCCEEDED(compositor->CreateVisual(&all_of_it)) &&
         SUCCEEDED(compositor->CreateVisual(&game_visual)) && SUCCEEDED(compositor->CreateVisual(&page_visual)) &&
         SUCCEEDED(all_of_it->AddVisual(game_visual.Get(), FALSE, nullptr)) &&
         SUCCEEDED(all_of_it->AddVisual(page_visual.Get(), TRUE, game_visual.Get())) && SUCCEEDED(screen->SetRoot(all_of_it.Get()));
}

static HRESULT show_page(HRESULT result, ICoreWebView2CompositionController* made) {
  if (!made) {
    MessageBoxA(
        window,
        "Koï needs Microsoft Edge WebView2, which comes with Windows 10 and 11. Install it from microsoft.com, then open Koï again.", "Koï",
        MB_ICONERROR);
    shell::quit();
    return result;
  }
  composition = made;
  composition.As(&controller);
  composition->put_RootVisualTarget(page_visual.Get());
  compositor->Commit();
  composition->add_CursorChanged(Callback<ICoreWebView2CursorChangedEventHandler>([](ICoreWebView2CompositionController* it, IUnknown*) {
                                   HCURSOR cursor = nullptr;
                                   if (SUCCEEDED(it->get_Cursor(&cursor)))
                                     SetClassLongPtrA(window, GCLP_HCURSOR, reinterpret_cast<LONG_PTR>(cursor)), SetCursor(cursor);
                                   return S_OK;
                                 }).Get(),
                                 nullptr);
  ComPtr<ICoreWebView2Controller2> back;
  controller.As(&back);
  back->put_DefaultBackgroundColor({0, 0, 0, 0});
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

// Drawn by us, the page does not get the mouse by itself. (Its kinds of event are Windows' own messages.)
static void mouse(HWND it, UINT what, WPARAM first, LPARAM second) {
  if (!composition) return;
  POINT at = {GET_X_LPARAM(second), GET_Y_LPARAM(second)};
  DWORD wheel = 0;
  if (what == WM_MOUSEWHEEL || what == WM_MOUSEHWHEEL) {
    ScreenToClient(it, &at);
    wheel = DWORD(GET_WHEEL_DELTA_WPARAM(first));
  } else if (what == WM_MOUSEMOVE) {
    TRACKMOUSEEVENT leave = {sizeof leave, TME_LEAVE, it, 0};
    TrackMouseEvent(&leave);
  } else if (what == WM_LBUTTONDOWN) {
    SetCapture(it);
    controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
  } else if (what == WM_LBUTTONUP) {
    ReleaseCapture();
  } else if (what == WM_MOUSELEAVE) {
    first = 0, at = {0, 0};
  }
  composition->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND(what), COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS(LOWORD(first)), wheel, at);
}

static LRESULT CALLBACK handle(HWND it, UINT what, WPARAM first, LPARAM second) {
  if ((what >= WM_MOUSEFIRST && what <= WM_MOUSELAST && what != WM_XBUTTONDOWN && what != WM_XBUTTONUP && what != WM_XBUTTONDBLCLK) ||
      what == WM_MOUSELEAVE) {
    mouse(it, what, first, second);
    return 0;
  }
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
  window = CreateWindowExA(WS_EX_NOREDIRECTIONBITMAP, "Koi", "Koï", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                           MulDiv(1280, dpi, 96), MulDiv(760, dpi, 96), nullptr, nullptr, kind.hInstance, nullptr);
  if (!prepare_screen()) {
    MessageBoxA(window, "Koï could not use the graphics card. Update its driver, then open Koï again.", "Koï", MB_ICONERROR);
    return;
  }
  ShowWindow(window, SW_SHOWDEFAULT);
  const auto changed = [](auto&&, auto&&) { on_main([] { page.pads(); }); };
  RawGameController::RawGameControllerAdded(changed);
  RawGameController::RawGameControllerRemoved(changed);
  CreateCoreWebView2EnvironmentWithOptions(
      nullptr, wide(data() + "/webview").c_str(), nullptr,
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>([](HRESULT result, ICoreWebView2Environment* made) {
        if (!made) return show_page(result, nullptr);
        environment = made;
        ComPtr<ICoreWebView2Environment3> newer;
        if (FAILED(environment.As(&newer))) return show_page(E_NOINTERFACE, nullptr);
        return newer->CreateCoreWebView2CompositionController(
            window, Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(show_page).Get());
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

std::optional<std::string> shell::download(const std::string& address, const std::function<bool(double)>& told) {
  ComPtr<IStream> stream;
  if (FAILED(URLOpenBlockingStreamA(nullptr, address.c_str(), &stream, 0, nullptr))) return {};
  STATSTG all = {};
  stream->Stat(&all, STATFLAG_NONAME);
  const double size = double(all.cbSize.QuadPart);
  std::string out;
  char some[65536];
  ULONG got = 0;
  while (SUCCEEDED(stream->Read(some, sizeof some, &got)) && got) {
    out.append(some, got);
    if (told && !told(size ? std::min(1.0, out.size() / size) : 0)) return {};
  }
  return out;
}

void shell::open_site(const std::string& address) {
  ShellExecuteW(window, L"open", wide(address).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

std::string shell::update_file() { return "Koi-Windows.exe"; }

// The installer, with nothing to answer: it waits for this Koï to close, shows how far it is, then opens the new one (koi.iss).
bool shell::place_update(const std::string& file) {
  std::wstring line = L"\"" + wide(file) + L"\" /SILENT /SUPPRESSMSGBOXES /NOCANCEL /OPEN=" + std::to_wstring(GetCurrentProcessId());
  STARTUPINFOW start = {sizeof start};
  PROCESS_INFORMATION made = {};
  if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &start, &made)) return false;
  CloseHandle(made.hThread);
  CloseHandle(made.hProcess);
  return true;
}

// ---- programs

// One that Koï starts, and stops when it ends itself
struct Program {
  HANDLE process = nullptr, thread = nullptr, in = nullptr, out = nullptr;
};

static HANDLE children() {
  static const HANDLE job = [] {
    const HANDLE made = CreateJobObjectA(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(made, JobObjectExtendedLimitInformation, &limits, sizeof limits);
    return made;
  }();
  return job;
}

// Not running yet: ResumeThread(its thread)
static std::optional<Program> launch(const std::vector<std::string>& words, const std::string& folder,
                                     const std::map<std::string, std::string>& settings, const std::string& log) {
  std::wstring line;
  for (const std::string& word : words) line += L"\"" + wide(word) + L"\" ";  // (paths and names: none has a quote, nor ends with \)
  std::map<std::wstring, std::wstring> variables;
  wchar_t* inherited = GetEnvironmentStringsW();
  for (const wchar_t* one = inherited; *one; one += wcslen(one) + 1)
    if (const wchar_t* equal = wcschr(one + 1, L'=')) variables[std::wstring(one, equal)] = equal + 1;
  FreeEnvironmentStringsW(inherited);
  for (const auto& [name, value] : settings) variables[wide(name)] = wide(value);
  std::wstring block;
  for (const auto& [name, value] : variables) block += name + L'=' + value + L'\0';
  block += L'\0';

  Program mine;
  SECURITY_ATTRIBUTES shared = {sizeof shared, nullptr, TRUE};
  HANDLE its_in = nullptr, its_out = nullptr;
  CreatePipe(&its_in, &mine.in, &shared, 0);
  CreatePipe(&mine.out, &its_out, &shared, 0);
  SetHandleInformation(mine.in, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(mine.out, HANDLE_FLAG_INHERIT, 0);
  const HANDLE errors = CreateFileW(log.empty() ? L"NUL" : wide(log).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &shared,
                                    log.empty() ? OPEN_EXISTING : CREATE_ALWAYS, 0, nullptr);
  STARTUPINFOW start = {};
  start.cb = sizeof start;
  start.dwFlags = STARTF_USESTDHANDLES;
  start.hStdInput = its_in, start.hStdOutput = its_out, start.hStdError = errors;
  PROCESS_INFORMATION made = {};
  const BOOL ok =
      CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                     block.data(), folder.empty() ? nullptr : wide(folder).c_str(), &start, &made);
  CloseHandle(its_in);
  CloseHandle(its_out);
  CloseHandle(errors);
  if (!ok) {
    CloseHandle(mine.in);
    CloseHandle(mine.out);
    return {};
  }
  AssignProcessToJobObject(children(), made.hProcess);
  mine.process = made.hProcess, mine.thread = made.hThread;
  return mine;
}

// Lets it run; tells each line it prints, then how it ended, on the main thread
static void follow(Program mine, std::function<void(const std::string&)> line, std::function<void(int)> ended) {
  ResumeThread(mine.thread);
  CloseHandle(mine.thread);
  std::thread([mine, line = std::move(line), ended = std::move(ended)] {
    std::string text;
    char some[4096];
    for (DWORD got = 0; ReadFile(mine.out, some, sizeof some, &got, nullptr) && got;) {
      text.append(some, got);
      for (size_t end; (end = text.find('\n')) != std::string::npos; text.erase(0, end + 1)) {
        std::string one = text.substr(0, end);
        if (one.ends_with('\r')) one.pop_back();
        shell::on_main([line, one] { line(one); });
      }
    }
    WaitForSingleObject(mine.process, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(mine.process, &code);
    CloseHandle(mine.out);
    shell::on_main([ended, code] { ended(int(code)); });
  }).detach();
}

void shell::start(const std::vector<std::string>& words, std::function<void(const std::string&)> line, std::function<void(int)> ended) {
  const auto mine = launch(words, "", {}, "");
  if (!mine) return ended(1);
  CloseHandle(mine->in);
  follow(*mine, std::move(line), std::move(ended));
}

// ---- the game: its frames come in textures shared with it (../engine/hub/nxhost.h), and go to the screen under the page

struct Frames {
  HANDLE map = nullptr;
  NxHost* block = nullptr;
  HANDLE process = nullptr;
  ComPtr<ID3D11Texture2D> textures[NXH_SLOTS], fresh[NXH_SLOTS];
  std::atomic<bool> over = false;
};
static Frames* frames;  // the main thread's; its own thread frees it
static Program game;

// The textures for a size, with their names in the game's process
static bool make_textures(const Frames& it, uint32_t width, uint32_t height, ComPtr<ID3D11Texture2D>* textures, uint64_t* names) {
  D3D11_TEXTURE2D_DESC kind = {};
  kind.Width = width, kind.Height = height, kind.MipLevels = kind.ArraySize = kind.SampleDesc.Count = 1;
  kind.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  kind.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
  kind.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
  for (int i = 0; i < NXH_SLOTS; i++) {
    ComPtr<IDXGIResource1> resource;
    HANDLE mine = nullptr, its = nullptr;
    if (FAILED(graphics->CreateTexture2D(&kind, nullptr, textures[i].ReleaseAndGetAddressOf())) || FAILED(textures[i].As(&resource)) ||
        FAILED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &mine)) ||
        !DuplicateHandle(GetCurrentProcess(), mine, it.process, &its, 0, FALSE, DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE))
      return false;
    names[i] = uint64_t(uintptr_t(its));
  }
  return true;
}

static bool change(volatile int32_t& state, int32_t from, int32_t to) {
  return InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(&state), to, from) == from;
}

static void show_frames(Frames* it, std::function<void()> opened) {
  NxHost& block = *it->block;
  ComPtr<ID3D11DeviceContext> context;
  graphics->GetImmediateContext(&context);
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDXGIAdapter> adapter;
  ComPtr<IDXGIFactory2> factory;
  graphics.As(&dxgi);
  dxgi->GetAdapter(&adapter);
  adapter->GetParent(IID_PPV_ARGS(&factory));
  ComPtr<IDXGISwapChain1> chain;
  uint32_t width = 0, height = 0;
  uint32_t asked_width = 0, asked_height = 0;
  int last = -1;
  while (!it->over) {
    if (block.resize_serial != block.resize_done) {
    } else if (asked_width) {  // the game draws in the new textures from now on
      for (int i = 0; i < NXH_SLOTS; i++) it->textures[i] = std::move(it->fresh[i]);
      asked_width = 0, last = -1;
    } else if (const uint64_t size = wanted; block.game_caps & NXH_CAP_RESIZE && size != (uint64_t(block.width) << 32 | block.height)) {
      uint64_t names[NXH_SLOTS];
      asked_width = uint32_t(size >> 32), asked_height = uint32_t(size);
      if (!make_textures(*it, asked_width, asked_height, it->fresh, names)) break;
      for (int i = 0; i < NXH_SLOTS; i++) block.new_handles[i] = names[i];
      block.new_width = asked_width, block.new_height = asked_height;
      InterlockedIncrement(reinterpret_cast<volatile LONG*>(&block.resize_serial));
    }
    int best = -1;
    for (int i = 0; i < NXH_SLOTS; i++)
      if (block.slot_state[i] == NXH_READY && (best < 0 || block.slot_frame[i] > block.slot_frame[best])) best = i;
    if (asked_width || best < 0 || !change(block.slot_state[best], NXH_READY, NXH_READING)) {
      Sleep(1);
      continue;
    }
    for (int i = 0; i < NXH_SLOTS; i++)
      if (i != best && block.slot_frame[i] < block.slot_frame[best]) change(block.slot_state[i], NXH_READY, NXH_FREE);
    if (width != block.width || height != block.height) {
      width = block.width, height = block.height;
      if (chain) {
        if (FAILED(chain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0))) break;
      } else {
        DXGI_SWAP_CHAIN_DESC1 kind = {};
        kind.Width = width, kind.Height = height, kind.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        kind.SampleDesc.Count = 1, kind.BufferCount = 3, kind.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        kind.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD, kind.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        if (FAILED(factory->CreateSwapChainForComposition(graphics.Get(), &kind, nullptr, &chain))) break;
        ComPtr<IDXGIDevice1> queue;
        graphics.As(&queue);
        queue->SetMaximumFrameLatency(1);
        shell::on_main([chain, opened] {
          game_visual->SetContent(chain.Get());
          compositor->Commit();
          opened();
        });
      }
    }
    ComPtr<ID3D11Texture2D> back;
    chain->GetBuffer(0, IID_PPV_ARGS(&back));
    context->CopyResource(back.Get(), it->textures[best].Get());
    back.Reset();
    chain->Present(1, 0);
    // The one before: the graphics card may still be reading this one
    if (last >= 0) InterlockedExchange(reinterpret_cast<volatile LONG*>(&block.slot_state[last]), NXH_FREE);
    last = best;
  }
  TerminateProcess(it->process, 1);  // (left the loop for an error; else it is over already)
  while (!it->over) Sleep(5);
  UnmapViewOfFile(it->block);
  CloseHandle(it->map);
  CloseHandle(it->process);
  delete it;
}

void shell::open_game(const std::vector<std::string>& words, const std::string& folder, const std::map<std::string, std::string>& settings,
                      std::function<void()> opened, std::function<void(const std::string&)> line, std::function<void()> ended) {
  auto it = std::make_unique<Frames>();
  static int count;
  const std::string name = "Local\\koi." + std::to_string(GetCurrentProcessId()) + "." + std::to_string(++count);
  it->map = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(NxHost), name.c_str());
  it->block = it->map ? static_cast<NxHost*>(MapViewOfFile(it->map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(NxHost))) : nullptr;
  if (!it->block) return ended();
  NxHost& block = *it->block;
  fit();
  const uint64_t size = wanted;
  block.version = NXH_VERSION, block.size = NXH_SIZE_V1, block.hub_pid = GetCurrentProcessId();
  block.width = uint32_t(size >> 32), block.height = uint32_t(size);
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDXGIAdapter> adapter;
  DXGI_ADAPTER_DESC card = {};
  graphics.As(&dxgi);
  dxgi->GetAdapter(&adapter);
  adapter->GetDesc(&card);
  block.adapter_luid_low = card.AdapterLuid.LowPart, block.adapter_luid_high = card.AdapterLuid.HighPart;

  std::vector<std::string> all = words;
  all.insert(all.end(), {"--hosted", name});
  const auto mine = launch(all, folder, settings, folder + "/log.txt");
  if (!mine) return ended();
  it->process = mine->process;
  uint64_t names[NXH_SLOTS];
  if (!make_textures(*it, block.width, block.height, it->textures, names)) {
    TerminateProcess(mine->process, 1);
    return ended();
  }
  for (int i = 0; i < NXH_SLOTS; i++) block.handles[i] = names[i];
  game = *mine;
  frames = it.release();
  std::thread(show_frames, frames, std::move(opened)).detach();
  follow(*mine, std::move(line), [ended](int) {
    CloseHandle(game.in);
    game = {};
    std::exchange(frames, nullptr)->over = true;
    game_visual->SetContent(nullptr);
    compositor->Commit();
    ended();
  });
}

void shell::tell_game(const std::string& line) {
  const std::string all = line + "\n";
  DWORD done = 0;
  if (game.in) WriteFile(game.in, all.data(), DWORD(all.size()), &done, nullptr);
}

void shell::stop_game() {
  if (!frames) return;
  frames->block->cmd = NXH_CMD_QUIT;
  InterlockedIncrement(reinterpret_cast<volatile LONG*>(&frames->block->cmd_serial));
}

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
