// Koi: a window with the page of web/, which sends the messages answered here.
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <thread>

#include "games.h"
#include "shell.h"

namespace fs = std::filesystem;

static std::map<std::string, std::string> icons;  // by the game's ID; the main thread's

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

static std::string described(const Library& library) {
  std::string out = std::string("{\"keys\":") + (library.keys ? "true" : "false") + ",\"games\":[";
  for (const Game& game : library.games) {
    if (out.back() == '}') out += ',';
    out += "{\"id\":" + quoted(game.id) + ",\"name\":" + quoted(game.name) + ",\"publisher\":" + quoted(game.publisher) +
           ",\"version\":" + quoted(game.version) + ",\"bytes\":" + std::to_string(game.size) +
           ",\"extras\":" + std::to_string(game.extras) + ",\"base\":" + (game.base ? "true" : "false") +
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

static std::vector<fs::path> lines(const std::string& text) {
  std::vector<fs::path> all;
  std::istringstream in(text);
  for (std::string line; std::getline(in, line);) all.push_back(line);
  return all;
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
    shell::script("koi.start(" + quoted(load(kept).value_or("")) + ")");
  } else if (name == "save") {
    store(kept, rest);
  } else if (name == "choose-folder") {
    shell::choose_folder([](const std::string& folder) { shell::script("koi.chosen(" + quoted(folder) + ")"); });
  } else if (name == "scan") {
    std::thread([folders = lines(rest)] {
      Library library = find_games(folders);
      std::vector<std::string> missing;
      for (Game& game : library.games) {
        if (auto image = load(cover(game.id)))
          game.icon = std::move(*image);
        else
          missing.push_back(game.id);
      }
      shell::on_main([library = std::move(library)] {
        for (const Game& game : library.games) icons[game.id] = game.icon;
        shell::script("koi.found(" + described(library) + ")");
      });
      if (!missing.empty()) fetch_covers(missing);
    }).detach();
  } else if (name == "fullscreen") {
    shell::set_fullscreen(rest == "on");
  } else if (name == "quit") {
    shell::quit();
  }
}

int main(int count, char** words) {
  if (count == 3 && std::string(words[1]) == "--list") {  // what a folder holds, without a window
    puts(described(find_games({words[2]})).c_str());
    return 0;
  }
  shell::run({file, message, [](bool on) { shell::script(on ? "koi.fullscreen(true)" : "koi.fullscreen(false)"); }});
}
