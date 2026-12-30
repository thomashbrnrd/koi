// Koi: a window with the page of web/, which sends the messages answered here.
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <numbers>
#include <set>
#include <sstream>
#include <thread>

#include "games.h"
#include "shell.h"

namespace fs = std::filesystem;

// By the game's ID; the main thread's
static std::map<std::string, std::string> icons;
static std::map<std::string, Game> games;
static fs::path keys;
static bool french;  // Koï's language, and the games' when they have it

static std::string quoted(const std::string& text) {  // for JavaScript
  std::string out = "\"";
  for (const char c : text) {
    if (static_cast<unsigned char>(c) < 0x20) {
      char code[8];
      snprintf(code, sizeof code, "\\u%04x", c);
      out += code;
    } else {
      if (c == '"' || c == '\\') out += '\\';
      out += c;
    }
  }
  return out + '"';
}

// From one pitch to another, fading. Not left to the page: WebKit gives its sounds 2.7 ms at a time, and they crackled while Koi started.
static std::string wave(double from, double to, double time) {
  constexpr uint32_t rate = 48000;
  const uint32_t count = uint32_t(2 * time * rate), bytes = 2 * count;
  std::string out;
  const auto add = [&out](uint32_t value, int size) {
    for (; size--; value >>= 8) out += char(value);
  };
  out += "RIFF";
  add(36 + bytes, 4);
  out += "WAVEfmt ";
  add(16, 4);
  add(1 | 1 << 16, 4);  // PCM, one channel
  add(rate, 4);
  add(2 * rate, 4);
  add(2 | 16 << 16, 4);
  out += "data";
  add(bytes, 4);
  double turn = 0;
  for (uint32_t i = 0; i < count; i++) {
    const double at = double(i) / count;
    turn += 2 * std::numbers::pi * from * std::pow(to / from, std::min(1.0, 2 * at)) / rate;
    const double volume = 0.07 * std::pow(0.007, at) * std::min(1.0, i / 240.0) * std::min(1.0, (count - i) / 240.0);
    add(uint32_t(int32_t(32767 * volume * std::sin(turn))), 2);
  }
  return out;
}

static std::string described(const Library& library) {
  std::string out = std::string("{\"keys\":") + (library.keys.empty() ? "false" : "true") + ",\"games\":[";
  for (const Game& game : library.games) {
    if (out.back() == '}') out += ',';
    out += "{\"id\":" + quoted(game.id) + ",\"name\":" + quoted(game.name) + ",\"publisher\":" + quoted(game.publisher) +
           ",\"version\":" + quoted(game.version) + ",\"bytes\":" + std::to_string(game.size) +
           ",\"extras\":" + std::to_string(game.extras.size()) + ",\"base\":" + (game.base ? "true" : "false") +
           ",\"icon\":" + (game.icon.empty() ? "false" : "true") + "}";
  }
  return out + "],\"unread\":" + std::to_string(library.unread) + "}";
}

static std::optional<std::string> load(const fs::path& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) return {};
  return std::string(std::istreambuf_iterator<char>(file), {});
}

static void store(const fs::path& path, const std::string& bytes) {
  std::error_code error;
  fs::create_directories(path.parent_path(), error);
  const fs::path fresh = path.string() + ".new";  // a crash while writing leaves the old one
  if (std::ofstream(fresh, std::ios::binary) << bytes << std::flush) fs::rename(fresh, path, error);
}

static fs::path cover(const std::string& id) { return fs::path(shell::data()) / "covers" / (id + ".jpg"); }

// The icons in the games are 256 pixels wide, too few for a large screen.
static void fetch_covers(const std::vector<std::string>& ids) {
  std::ifstream list(shell::resources() + "/covers.txt");
  list.ignore(1000, '\n');  // where it comes from
  std::map<std::string, std::string> pictures;
  for (std::string id, picture; list >> id >> picture;) pictures[id] = picture;
  for (const std::string& id : ids) {
    if (!pictures.contains(id)) continue;
    auto image = shell::download("https://img-eshop.cdn.nintendo.net/i/" + pictures[id] + ".jpg");
    if (!image || !image->starts_with("\xff\xd8")) continue;
    store(cover(id), *image);
    shell::on_main([id, image = std::move(*image)] {
      icons[id] = image;
      shell::script("koi.cover(" + quoted(id) + ")");
    });
  }
}

static fs::path home(const std::string& id) { return fs::path(shell::data()) / "games" / id; }

static bool prepared(const std::string& id) { return fs::exists(home(id) / "pack" / "game.txt"); }

static std::array<int, 3> numbers(const std::string& version) {
  std::array<int, 3> n = {};
  sscanf(version.c_str(), "%d.%d.%d", &n[0], &n[1], &n[2]);
  return n;
}

// What the installation wrote of the game in its game.txt: its "version", the engine's "recipe" ("" in the first ones)
static std::string installed(const std::string& id, const std::string& what) {
  std::istringstream lines(load(home(id) / "pack" / "game.txt").value_or(""));
  for (std::string line; std::getline(lines, line);)
    if (line.starts_with(what + " ")) return line.substr(what.size() + 1);
  return "";
}

// The games that can be played, then those to update: the engine asks for it, or the player has a newer version
static void tell_prepared() {
  const int recipe = atoi(load(shell::resources() + "/engine/pipeline/recipe").value_or("1").c_str());
  std::string ids, old;
  for (const auto& [id, game] : games) {
    if (!prepared(id)) continue;
    const bool playable = std::max(1, atoi(installed(id, "recipe").c_str())) >= recipe;
    if (playable) ids += (ids.empty() ? "" : ",") + quoted(id);
    if (!playable || numbers(game.version) > numbers(installed(id, "version"))) old += (old.empty() ? "" : ",") + quoted(id);
  }
  shell::script("koi.prepared([" + ids + "],[" + old + "])");
}

static void tell_pads() {
  std::string names;
  for (const std::string& name : shell::pads()) names += (names.empty() ? "" : ",") + quoted(name);
  shell::script("koi.pads([" + names + "])");
}

static void prepare(const std::string& id) {
  const auto found = games.find(id);
  if (found == games.end()) return;
  if (!fs::exists(shell::resources() + "/engine")) return shell::script("koi.done(" + quoted(id) + ",12)");
  const std::string engine = shell::resources() + "/engine";
  std::vector<std::string> words = {engine + "/bin/python", shell::resources() + "/prepare.py", engine, shell::data(), id, keys.string()};
  for (const fs::path& path : found->second.files) words.push_back(path.string());
  shell::start(
      words, [id](const std::string& line) { shell::script("koi.progress(" + quoted(id) + "," + quoted(line) + ")"); },
      [id](int code) {
        if (code == 0) {
          std::error_code error;
          fs::remove_all(fs::path(shell::data()) / "work" / id, error);
          tell_prepared();
        }
        shell::script("koi.done(" + quoted(id) + "," + std::to_string(code) + ")");
      });
}

// What an installed game lacks: add-ons that arrived since, or the Mii heads of a newer Koï
static void complete() {
  static std::set<std::string> tried;  // once is enough until Koï is opened again
  for (const auto& [id, game] : games) {
    if (!prepared(id) || !tried.insert(id).second) continue;
    std::set<fs::path> missing;
    for (const auto& [extra, path] : game.extras)
      if (!fs::exists(home(id) / "files/dlc" / extra)) missing.insert(path);
    if (missing.empty() && fs::exists(home(id) / "sysdata/heads-1")) continue;
    const std::string engine = shell::resources() + "/engine";
    std::vector<std::string> words = {
        engine + "/bin/python", shell::resources() + "/prepare.py", engine, shell::data(), id, keys.string(), "--add"};
    for (const fs::path& path : missing) words.push_back(path.string());
    shell::start(words, [](const std::string&) {}, [](int) {});
  }
}

// What the game's engine says: the Home button, or a game that asks who plays (its first line opens the page's screen)
static void heard(const std::string& line) {
  if (line == "home") {
    shell::script("koi.menu()");
  } else if (line.starts_with("seats ")) {
    shell::script("koi.seats(" + quoted(line) + ")");
  } else if (line == "seated") {
    shell::script("koi.seated()");
  } else if (line.starts_with("fps ")) {
    shell::script("koi.fps(" + std::to_string(atoi(line.c_str() + 4)) + ")");
  }
}

static void play(const std::string& id, const std::string& name) {
  if (!games.contains(id) || !prepared(id)) return shell::script("koi.ended()");
  const fs::path saves = fs::path(shell::data()) / "saves" / id;  // apart: they outlive the game's files
  std::error_code error;
  fs::create_directories(saves, error);
  const auto log = [&id](int age) { return home(id) / "run" / (age ? "log." + std::to_string(age) + ".txt" : "log.txt"); };
  for (int age = 10; age; age--) fs::rename(log(age - 1), log(age), error);  // a crash stays readable after the next starts
  shell::open_game(
      {shell::resources() + "/engine/build/engine/koi_engine", (home(id) / "files").string()}, (home(id) / "run").string(),
      {{"NX_LAUNCHER", "1"},
       {"NX_GAME_PACK", (home(id) / "pack").string()},
       {"NX_SAVE_DIR", saves.string()},
       {"NX_LANGUAGE", french && games[id].french ? "fr" : "en-US"},
       {"NX_PLAYER_NAME", name}},
      [] { shell::script("koi.opened()"); }, heard, [] { shell::script("koi.ended()"); });
}

// ---- Koï's own updates, when the player asks for them

static const std::string releases = "https://github.com/thomashbrnrd/koi/releases";
static std::shared_ptr<std::atomic<bool>> updating;  // false once the player gives up

// KOI_PRETEND=0.0.1 is an older one, to try an update. One built by hand has no version, and is left alone.
static std::string own_version() {
  const char* pretend = getenv("KOI_PRETEND");
  return pretend ? pretend : load(shell::resources() + "/version").value_or("");
}

static void look_for_update() {
  const std::string mine = own_version();
  if (mine.empty()) return;
  std::thread([mine] {
    const std::string before = "/releases/tag/v";  // the latest comes first; the time, for a fresh answer
    const std::string list = shell::download(releases + ".atom?" + std::to_string(time(nullptr))).value_or("");
    const size_t at = list.find(before);
    if (at == std::string::npos) return;
    const size_t start = at + before.size();
    const std::string latest = list.substr(start, list.find('"', start) - start);
    if (numbers(latest) > numbers(mine)) shell::on_main([latest] { shell::script("koi.update(" + quoted(latest) + ")"); });
  }).detach();
}

static void update(const std::string& version) {
  if (shell::update_file().empty()) return shell::open_site(releases);
  updating = std::make_shared<std::atomic<bool>>(true);
  std::thread([version, wanted = updating] {
    const std::string name = shell::update_file();
    const auto bytes = shell::download(releases + "/download/v" + version + "/" + name, [last = -1, wanted](double done) mutable {
      if (const int percent = int(100 * done); percent != last) {
        last = percent;
        if (*wanted) shell::on_main([percent] { shell::script("koi.updating(" + std::to_string(percent) + ")"); });
      }
      return wanted->load();
    });
    const fs::path file = fs::path(shell::data()) / "update" / name;
    if (bytes) store(file, *bytes);
    const bool placed = bytes && *wanted && shell::place_update(file.string());
    shell::on_main([placed, wanted] {
      if (placed) return shell::quit();
      if (*wanted) shell::script("koi.updating(-1)");
    });
  }).detach();
}

static std::vector<std::string> lines(const std::string& text) {
  std::vector<std::string> all;
  std::istringstream in(text);
  for (std::string line; std::getline(in, line);) all.push_back(line);
  return all;
}

static std::vector<fs::path> paths(const std::string& text) {
  const auto all = lines(text);
  return {all.begin(), all.end()};
}

static std::optional<std::string> file(const std::string& address) {
  if (address.starts_with("/art/")) {
    const auto icon = icons.find(fs::path(address).stem().string());
    return icon == icons.end() ? std::nullopt : std::optional(icon->second);
  }
  return load(shell::resources() + "/web/" + fs::path(address).filename().string());
}

static void message(const std::string& text) {
  const size_t space = text.find(' ');
  const std::string name = text.substr(0, space), rest = space == std::string::npos ? "" : text.substr(space + 1);
  const fs::path kept = fs::path(shell::data()) / "state.json";
  if (name == "ready") {
    shell::script("koi.start(" + quoted(load(kept).value_or("")) + "," + quoted(own_version()) + ")");
    tell_pads();
    std::error_code error;
    fs::remove_all(fs::path(shell::data()) / "update", error);  // the one that has just been put in place
    look_for_update();
  } else if (name == "save") {
    store(kept, rest);
  } else if (name == "choose-folder") {
    shell::choose_folder(lines(rest), [](const std::string& folder) { shell::script("koi.chosen(" + quoted(folder) + ")"); });
  } else if (name == "language") {  // its code, then the words of the system's menu
    std::vector<std::string> words = lines(rest);
    french = words[0] == "fr";
    words.erase(words.begin());
    shell::name_menu(words);
  } else if (name == "scan") {
    std::thread([folders = paths(rest), french = french] {
      Library library = find_games(folders, french);
      std::vector<std::string> missing;
      for (Game& game : library.games) {
        if (auto image = load(cover(game.id)))
          game.icon = std::move(*image);
        else
          missing.push_back(game.id);
      }
      shell::on_main([library = std::move(library)] {
        keys = library.keys;
        for (const Game& game : library.games) icons[game.id] = game.icon, games[game.id] = game;
        tell_prepared();
        complete();
        shell::script("koi.found(" + described(library) + ")");
      });
      if (!missing.empty()) fetch_covers(missing);
    }).detach();
  } else if (name == "prepare") {
    prepare(rest);
  } else if (name == "play") {
    const size_t end = rest.find('\n');  // the game, then the player's name
    play(rest.substr(0, end), rest.substr(end + 1));
  } else if (name == "tell") {
    shell::tell_game(rest);
  } else if (name == "stop") {
    shell::stop_game();
  } else if (name == "fullscreen") {
    shell::set_fullscreen(rest == "on");
  } else if (name == "sound") {
    double from = 0, to = 0, time = 0;
    if (std::istringstream(rest) >> from >> to >> time) shell::play(wave(from, to, time));
  } else if (name == "update") {
    update(rest);
  } else if (name == "update-stop") {
    if (updating) *updating = false;
  } else if (name == "site") {
    shell::open_site(releases);
  } else if (name == "quit") {
    shell::quit();
  }
}

int main(int count, char** words) {
  if (count == 3 && std::string(words[1]) == "--list") {  // what a folder holds, without a window
    puts(described(find_games({words[2]})).c_str());
    return 0;
  }
  shell::run({file, message, [](bool on) { shell::script(on ? "koi.fullscreen(true)" : "koi.fullscreen(false)"); }, tell_pads});
}
