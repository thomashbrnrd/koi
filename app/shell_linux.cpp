// Linux: GTK's window, its page shown by WebKitGTK, and a few services.
#include <libsoup/soup.h>
#include <webkit/webkit.h>

#include <filesystem>
#include <fstream>
#include <memory>

#include "shell.h"

namespace fs = std::filesystem;

static shell::Page page;
static GtkApplication* app;
static GtkWindow* window;
static WebKitWebView* web;

static void answer(WebKitURISchemeRequest* request, gpointer) {
  const std::string path = webkit_uri_scheme_request_get_path(request);
  const auto data = page.file(path);
  if (!data) {
    GError* error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "not found");
    webkit_uri_scheme_request_finish_error(request, error);
    return g_error_free(error);
  }
  const std::map<std::string, const char*> types = {
      {".html", "text/html"}, {".css", "text/css"}, {".js", "text/javascript"}, {".jpg", "image/jpeg"}};
  const auto type = types.find(fs::path(path).extension().string());
  GInputStream* stream = g_memory_input_stream_new_from_data(g_memdup2(data->data(), data->size()), gssize(data->size()), g_free);
  webkit_uri_scheme_request_finish(request, stream, gint64(data->size()), type == types.end() ? "application/octet-stream" : type->second);
  g_object_unref(stream);
}

static void opened(GtkApplication*, gpointer) {
  WebKitWebContext* context = webkit_web_context_get_default();
  webkit_web_context_register_uri_scheme(context, "koi", answer, nullptr, nullptr);
  webkit_security_manager_register_uri_scheme_as_secure(webkit_web_context_get_security_manager(context), "koi");  // for the controllers
  web = WEBKIT_WEB_VIEW(webkit_web_view_new());
  WebKitUserContentManager* messages = webkit_web_view_get_user_content_manager(web);
  g_signal_connect(messages, "script-message-received::koi", G_CALLBACK(+[](WebKitUserContentManager*, JSCValue* value, gpointer) {
                     char* text = jsc_value_to_string(value);
                     page.message(text);
                     g_free(text);
                   }),
                   nullptr);
  webkit_user_content_manager_register_script_message_handler(messages, "koi", nullptr);

  window = GTK_WINDOW(gtk_application_window_new(app));
  gtk_window_set_title(window, "Koï");
  gtk_window_set_default_size(window, 1280, 760);
  gtk_widget_set_size_request(GTK_WIDGET(web), 800, 500);
  gtk_window_set_child(window, GTK_WIDGET(web));
  g_signal_connect(window, "notify::fullscreened",
                   G_CALLBACK(+[](GtkWindow* it, GParamSpec*, gpointer) { page.fullscreen(gtk_window_is_fullscreen(it)); }), nullptr);
  GFile* inputs = g_file_new_for_path("/dev/input");
  static GFileMonitor* changes = g_file_monitor_directory(inputs, G_FILE_MONITOR_NONE, nullptr, nullptr);
  g_object_unref(inputs);
  if (changes) g_signal_connect(changes, "changed", G_CALLBACK(+[] { page.pads(); }), nullptr);
  webkit_web_view_load_uri(web, "koi://app/index.html");
  gtk_window_present(window);
}

void shell::run(const Page& the_page) {
  page = the_page;
  app = gtk_application_new("io.github.thomashbrnrd.Koi", G_APPLICATION_DEFAULT_FLAGS);
  g_signal_connect(app, "activate", G_CALLBACK(+[](GtkApplication* it, gpointer data) {
                     if (window) return gtk_window_present(window);  // started a second time
                     opened(it, data);
                   }),
                   nullptr);
  g_application_run(G_APPLICATION(app), 0, nullptr);
}

void shell::quit() { g_application_quit(G_APPLICATION(app)); }

std::vector<std::string> shell::pads() {
  std::vector<std::string> names;
  std::error_code error;
  for (const auto& one : fs::directory_iterator("/sys/class/input", error)) {
    if (!one.path().filename().string().starts_with("js")) continue;
    std::ifstream can(one.path() / "device/capabilities/key");  // words of 64 bits, the highest first
    std::vector<uint64_t> bits;
    for (uint64_t word; can >> std::hex >> word;) bits.insert(bits.begin(), word);
    if (bits.size() < 5 || !(bits[4] >> 48 & 1)) continue;  // no button 304 (BTN_GAMEPAD): a mouse or a sensor
    std::ifstream file(one.path() / "device/name");
    if (std::string name; std::getline(file, name)) names.push_back(name);
  }
  return names;
}

void shell::script(const std::string& code) {
  webkit_web_view_evaluate_javascript(web, code.data(), gssize(code.size()), nullptr, nullptr, nullptr, nullptr, nullptr);
}

void shell::on_main(std::function<void()> work) {
  g_idle_add_once(
      [](gpointer data) {
        const std::unique_ptr<std::function<void()>> own(static_cast<std::function<void()>*>(data));
        (*own)();
      },
      new std::function<void()>(std::move(work)));
}

void shell::set_fullscreen(bool on) { on ? gtk_window_fullscreen(window) : gtk_window_unfullscreen(window); }

void shell::play(const std::string& wave) {
  static std::map<std::string, GtkMediaStream*> ready;  // GTK only plays files
  GtkMediaStream*& sound = ready[wave];
  if (!sound) {
    const std::string path = std::string(g_get_user_cache_dir()) + "/koi-" + std::to_string(ready.size()) + ".wav";
    g_mkdir_with_parents(g_get_user_cache_dir(), 0700);
    g_file_set_contents(path.c_str(), wave.data(), gssize(wave.size()), nullptr);
    sound = gtk_media_file_new_for_filename(path.c_str());
  }
  gtk_media_stream_seek(sound, 0);
  gtk_media_stream_play(sound);
}

void shell::name_menu(const std::vector<std::string>&) {}  // no such menu here

void shell::choose_folder(const std::vector<std::string>& words, std::function<void(const std::string&)> chosen) {
  GtkFileDialog* dialog = gtk_file_dialog_new();
  gtk_file_dialog_set_title(dialog, words[0].c_str());
  gtk_file_dialog_set_accept_label(dialog, words[1].c_str());
  gtk_file_dialog_select_folder(
      dialog, window, nullptr,
      [](GObject* source, GAsyncResult* result, gpointer data) {
        const std::unique_ptr<std::function<void(const std::string&)>> own(static_cast<std::function<void(const std::string&)>*>(data));
        GFile* folder = gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(source), result, nullptr);
        if (!folder) return;
        if (char* path = g_file_get_path(folder)) {
          (*own)(path);
          g_free(path);
        }
        g_object_unref(folder);
      },
      new std::function<void(const std::string&)>(std::move(chosen)));
  g_object_unref(dialog);
}

std::optional<std::string> shell::download(const std::string& address, const std::function<bool(double)>&) {
  SoupSession* session = soup_session_new();
  SoupMessage* request = soup_message_new("GET", address.c_str());
  GBytes* bytes = soup_session_send_and_read(session, request, nullptr, nullptr);
  std::optional<std::string> out;
  if (bytes && soup_message_get_status(request) == SOUP_STATUS_OK) {
    gsize size = 0;
    const auto* data = static_cast<const char*>(g_bytes_get_data(bytes, &size));
    out.emplace(data, size);
  }
  if (bytes) g_bytes_unref(bytes);
  g_object_unref(request);
  g_object_unref(session);
  return out;
}

void shell::open_site(const std::string& address) { gtk_show_uri(GTK_WINDOW(window), address.c_str(), GDK_CURRENT_TIME); }

// Flatpak keeps an app from replacing itself
std::string shell::update_file() { return ""; }
bool shell::place_update(const std::string&) { return false; }

// The engine does not run games here yet: main.cpp says so before it gets to these
void shell::open_game(const std::vector<std::string>&, const std::string&, const std::map<std::string, std::string>&, std::function<void()>,
                      std::function<void(const std::string&)>, std::function<void()> ended) {
  ended();
}
void shell::tell_game(const std::string&) {}
void shell::stop_game() {}
void shell::start(const std::vector<std::string>&, std::function<void(const std::string&)>, std::function<void(int)> ended) { ended(12); }

std::string shell::resources() { return (fs::read_symlink("/proc/self/exe").parent_path().parent_path() / "share/koi").string(); }

std::string shell::data() { return std::string(g_get_user_data_dir()) + "/Koi"; }
