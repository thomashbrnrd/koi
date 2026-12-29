#include "games.h"

#include <zlib.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>

#include "aes.h"

namespace fs = std::filesystem;
using Keys = std::map<std::string, std::string>;

// ---- Bytes. Every read is checked: a damaged file throws, and is left out.

template <class T>
static T number(const std::string& data, size_t at) {
  if (at > data.size() || data.size() - at < sizeof(T)) throw std::runtime_error("cut short");
  T value;
  memcpy(&value, &data[at], sizeof(T));
  return value;
}

static std::string part(const std::string& data, size_t at, size_t size) {
  if (at > data.size() || data.size() - at < size) throw std::runtime_error("cut short");
  return data.substr(at, size);
}

static std::string word(const std::string& data, size_t at, size_t size) { return part(data, at, size).c_str(); }  // up to its first zero

static std::string read(std::ifstream& file, uint64_t at, uint64_t size) {
  if (size > 64 << 20) throw std::runtime_error("too large for what Koi reads");
  std::string data(size, 0);
  file.clear();
  if (!file.seekg(std::streamoff(at)).read(data.data(), std::streamsize(size))) throw std::runtime_error("cut short");
  return data;
}

static std::string hex(const std::string& data) {
  std::string text;
  for (const unsigned char c : data) (text += "0123456789abcdef"[c >> 4]) += "0123456789abcdef"[c & 15];
  return text;
}

static std::string unhex(const std::string& text) {
  std::string data;
  for (size_t i = 0; i + 1 < text.size(); i += 2) data += char(std::stoi(text.substr(i, 2), nullptr, 16));
  return data;
}

static std::string hex(uint64_t id) {
  std::string big(8, 0);
  for (int i = 0; i < 8; i++) big[i] = char(id >> (56 - 8 * i));
  return hex(big);
}

// ---- AES-128, in the console's ways

static std::string exclusive_or(std::string a, const std::string& b) {
  for (size_t i = 0; i < a.size(); i++) a[i] ^= b[i];
  return a;
}

static std::string decrypt_xts(const std::string& key, const std::string& data) {
  std::string masks;
  for (size_t sector = 0; sector < data.size() / 0x200; sector++) {
    std::string mask(16, 0);
    mask[15] = char(sector);  // big-endian, unlike the standard
    mask = aes_encrypt(key.substr(16), mask);
    for (int block = 0; block < 0x20; block++) {
      masks += mask;
      int carry = 0;
      for (char& c : mask) {
        const int doubled = (c & 0xff) << 1 | carry;
        c = char(doubled);
        carry = doubled >> 8;
      }
      if (carry) mask[0] ^= 0x87;
    }
  }
  return exclusive_or(aes_decrypt(key.substr(0, 16), exclusive_or(data, masks)), masks);
}

static std::string decrypt_ctr(const std::string& key, const std::string& high, uint64_t at, const std::string& data) {
  std::string counters;
  for (uint64_t block = at / 16; counters.size() < data.size(); block++) {
    counters += high;
    for (int i = 56; i >= 0; i -= 8) counters += char(block >> i);
  }
  return exclusive_or(data, aes_encrypt(key, counters));
}

// ---- Containers

struct Span {
  uint64_t at, size;
};

// The files of a PFS0 (an .nsp itself, or a section of one of its contents) or of an HFS0 (a part of a cartridge, at `base`).
// `load` reads a part of it.
template <class Load>
static std::map<std::string, Span> list_files(Load load, uint64_t base = 0) {
  const std::string head = load(base, 16);
  const bool cartridge = !head.compare(0, 4, "HFS0");
  if (!cartridge && head.compare(0, 4, "PFS0")) throw std::runtime_error("not a package");
  const uint64_t count = number<uint32_t>(head, 4), names_size = number<uint32_t>(head, 8), entry = cartridge ? 64 : 24;
  const std::string table = load(base + 16, count * entry + names_size);
  std::map<std::string, Span> files;
  for (uint64_t i = 0; i < count; i++) {
    const size_t name = count * entry + number<uint32_t>(table, i * entry + 16);
    files[part(table, name, table.size() - name).c_str()] = {base + 16 + table.size() + number<uint64_t>(table, i * entry),
                                                             number<uint64_t>(table, i * entry + 8)};
  }
  return files;
}

static const std::string& key(const Keys& keys, const std::string& name) {
  const auto found = keys.find(name);
  if (found == keys.end()) throw std::runtime_error("no " + name);
  return found->second;
}

// The first section of a content (.nca), decrypted: its files start at the end of its hashes.
static std::string open_content(std::ifstream& file, const std::map<std::string, Span>& files, const std::string& name, const Keys& keys) {
  const auto found = files.find(name);
  if (found == files.end()) throw std::runtime_error("no " + name);
  const Span span = found->second;
  const std::string head = decrypt_xts(key(keys, "header_key"), read(file, span.at, 0xc00));
  if (head.compare(0x200, 4, "NCA3")) throw std::runtime_error("not a content");
  const int generation = std::max(number<uint8_t>(head, 0x206), number<uint8_t>(head, 0x220));
  const std::string master = hex(std::string(1, char(std::max(generation - 1, 0))));
  const std::string rights = part(head, 0x230, 16);
  std::string content_key;
  if (rights == std::string(16, 0)) {
    static const char* const areas[] = {"application", "ocean", "system"};
    const int area = number<uint8_t>(head, 0x207);
    if (area > 2) throw std::runtime_error("unknown key area");
    std::string kind = std::string("key_area_key_") + areas[area] + "_", area_key;
    if (keys.contains(kind + master)) {
      area_key = key(keys, kind + master);
    } else {  // some key files leave it out: it comes from the others
      area_key = key(keys, "master_key_" + master);
      for (const std::string& source :
           {std::string("aes_kek_generation_source"), kind + "source", std::string("aes_key_generation_source")})
        area_key = aes_decrypt(area_key, key(keys, source));
    }
    content_key = aes_decrypt(area_key, part(head, 0x320, 16));
  } else {
    const auto ticket = files.find(hex(rights) + ".tik");
    if (ticket == files.end()) throw std::runtime_error("no ticket");
    content_key = aes_decrypt(key(keys, "titlekek_" + master), read(file, ticket->second.at + 0x180, 16));
  }
  const uint64_t start = uint64_t(number<uint32_t>(head, 0x240)) * 0x200, end = uint64_t(number<uint32_t>(head, 0x244)) * 0x200;
  if (end < start || end > span.size) throw std::runtime_error("wrong section");
  std::string data = read(file, span.at + start, end - start);
  const int protection = number<uint8_t>(head, 0x404);
  if (protection == 3) {
    std::string high = part(head, 0x540, 8);
    std::reverse(high.begin(), high.end());
    data = decrypt_ctr(content_key, high, start, data);
  } else if (protection != 1) {
    throw std::runtime_error("unknown protection");
  }
  const bool tree = number<uint8_t>(head, 0x402) == 0;  // a RomFS, else a PFS0
  const uint64_t inside = number<uint64_t>(head, tree ? 0x490 : 0x440);
  if (inside > data.size()) throw std::runtime_error("wrong section");
  return data.substr(inside);
}

static std::map<std::string, std::string> tree_files(const std::string& data) {  // those of a RomFS, without their folders
  const uint64_t table = number<uint64_t>(data, 0x38), size = number<uint64_t>(data, 0x40), start = number<uint64_t>(data, 0x48);
  const std::string entries = part(data, table, size);
  std::map<std::string, std::string> files;
  for (size_t at = 0; at + 0x20 <= entries.size();) {
    const uint32_t length = number<uint32_t>(entries, at + 0x1c);
    files[part(entries, at + 0x20, length)] = part(data, start + number<uint64_t>(entries, at + 8), number<uint64_t>(entries, at + 16));
    at += 0x20 + (size_t(length) + 3) / 4 * 4;
  }
  return files;
}

// ---- Games

struct Control {
  std::string name, publisher, version, icon;
  bool french = false;
};

// The names, 0x300 bytes for each language. Recent games have them compressed.
static std::string read_names(const std::string& facts) {
  if (number<uint8_t>(facts, 0x3215) != 1) return part(facts, 0, 0x3000);
  std::string packed = part(facts, 2, number<uint16_t>(facts, 0)), names(0x6000, 0);
  z_stream stream{};
  stream.next_in = reinterpret_cast<Bytef*>(packed.data()), stream.avail_in = uInt(packed.size());
  stream.next_out = reinterpret_cast<Bytef*>(names.data()), stream.avail_out = uInt(names.size());
  inflateInit2(&stream, -15);
  const int result = inflate(&stream, Z_FINISH);
  inflateEnd(&stream);
  if (result != Z_STREAM_END) throw std::runtime_error("wrong names");
  return names;
}

static Control read_control(const std::string& data, bool french) {
  static const char* const languages[] = {"AmericanEnglish", "BritishEnglish",       "Japanese",          "French",
                                          "German",          "LatinAmericanSpanish", "Spanish",           "Italian",
                                          "Dutch",           "CanadianFrench",       "Portuguese",        "Russian",
                                          "Korean",          "TraditionalChinese",   "SimplifiedChinese", "BrazilianPortuguese"};
  std::vector<int> order = {0, 1, 3, 9, 2, 4, 5, 6, 7, 8, 10, 11, 12, 13, 14, 15};  // English, then French, then any
  if (french) std::rotate(order.begin(), order.begin() + 2, order.begin() + 4);
  const auto files = tree_files(data);
  const std::string& facts = files.at("control.nacp");
  const std::string names = read_names(facts);
  Control control{.name = {},
                  .publisher = {},
                  .version = word(facts, 0x3060, 16),
                  .icon = {},
                  .french = (number<uint32_t>(facts, 0x302c) & 0x208) != 0};
  for (const int i : order) {
    if (control.name.empty()) control.name = word(names, i * 0x300, 0x200), control.publisher = word(names, i * 0x300 + 0x200, 0x100);
    const auto icon = files.find(std::string("icon_") + languages[i] + ".dat");
    if (control.icon.empty() && icon != files.end()) control.icon = icon->second;
  }
  return control;
}

struct Found {  // a game, while its files are read
  Game game;
  uint32_t version = 0;  // of the newest file that described it
};

// `known`: the titles and versions read so far. The same one in a second file (an .nsp and its .xcz) is left out.
static void read_package(const fs::path& path, const Keys& keys, bool french, std::map<uint64_t, Found>& found,
                         std::set<std::pair<uint64_t, uint32_t>>& known) {
  std::ifstream file(path, std::ios::binary);
  const auto load = [&](uint64_t at, uint64_t size) { return read(file, at, size); };
  const bool cartridge = load(0x100, 4) == "HEAD";
  const auto files = cartridge ? list_files(load, list_files(load, number<uint64_t>(load(0x130, 8), 0)).at("secure").at) : list_files(load);
  std::set<std::pair<uint64_t, uint32_t>> here;  // known once the whole file is read: a damaged one does not hide a good one
  std::set<uint64_t> counted;                    // a file with a game and its update counts once
  for (const auto& [name, span] : files) {
    if (!name.ends_with(".cnmt.nca")) continue;
    const std::string section = open_content(file, files, name, keys);
    const auto inside = list_files([&](uint64_t at, uint64_t size) { return part(section, at, size); });
    if (inside.empty()) continue;
    const std::string meta = part(section, inside.begin()->second.at, inside.begin()->second.size);
    const uint64_t title = number<uint64_t>(meta, 0);
    const uint32_t version = number<uint32_t>(meta, 8);
    const int type = number<uint8_t>(meta, 12);
    if (type < 0x80 || type > 0x82) continue;  // neither a game, an update nor an add-on
    if (known.contains({title, version})) continue;
    here.insert({title, version});
    const uint64_t id = type == 0x80 ? title : number<uint64_t>(meta, 0x20);
    Found& entry = found[id];
    entry.game.id = hex(id);
    if (counted.insert(id).second) entry.game.size += fs::file_size(path), entry.game.files.push_back(path);
    if (type == 0x82) {
      entry.game.extras[hex(title)] = path;
      continue;
    }
    if (type == 0x80) entry.game.base = true;
    if (!entry.game.name.empty() && version <= entry.version) continue;
    const size_t records = 0x20 + number<uint16_t>(meta, 14);
    for (int i = 0; i < number<uint16_t>(meta, 16); i++) {
      if (number<uint8_t>(meta, records + i * 0x38 + 0x36) != 3) continue;  // 3: the one with the name and the icon
      Control control = read_control(open_content(file, files, hex(part(meta, records + i * 0x38 + 0x20, 16)) + ".nca", keys), french);
      entry.version = version;
      entry.game.name = control.name, entry.game.publisher = control.publisher, entry.game.version = control.version;
      entry.game.french = control.french;
      if (!control.icon.empty()) entry.game.icon = control.icon;
      break;
    }
  }
  known.merge(here);
}

static Keys read_keys(const fs::path& path) {
  Keys keys;
  std::ifstream file(path);
  for (std::string line; std::getline(file, line);) {
    std::erase_if(line, [](unsigned char c) { return isspace(c); });
    const size_t equal = line.find('=');
    if (equal == std::string::npos || line.find_first_not_of("0123456789abcdefABCDEF", equal + 1) != std::string::npos) continue;
    keys[line.substr(0, equal)] = unhex(line.substr(equal + 1));
  }
  const auto header = keys.find("header_key");
  return header != keys.end() && header->second.size() == 32 ? keys : Keys{};
}

Library find_games(const std::vector<fs::path>& folders, bool french) {
  Library library;
  std::vector<fs::path> packages, key_files;
  for (const fs::path& folder : folders) {
    std::error_code error;
    for (auto at = fs::recursive_directory_iterator(folder, fs::directory_options::skip_permission_denied, error);
         !error && at != fs::recursive_directory_iterator(); at.increment(error)) {
      std::error_code gone;
      if (at->path().extension() == ".app") at.disable_recursion_pending();
      if (!at->is_regular_file(gone) || at->path().filename().string().starts_with("._")) continue;
      std::string end = at->path().extension().string();
      std::transform(end.begin(), end.end(), end.begin(), ::tolower);
      if (end == ".nsp" || end == ".nsz" || end == ".xci" || end == ".xcz") packages.push_back(at->path());
      if (at->path().filename() == "prod.keys") key_files.push_back(at->path());
    }
  }
  // Then where the emulators and the tools keep theirs
  const char* home = getenv("HOME");
  if (!home) home = getenv("USERPROFILE");
  for (const char* usual :
       {".switch", "Library/Application Support/Ryujinx/system", "Library/Application Support/eden/keys", "AppData/Roaming/Ryujinx/system",
        "AppData/Roaming/eden/keys", ".config/Ryujinx/system", ".local/share/eden/keys"})
    if (home) key_files.push_back(fs::path(home) / usual / "prod.keys");

  Keys keys;
  for (const fs::path& path : key_files)
    if (keys.empty() && !(keys = read_keys(path)).empty()) library.keys = path;
  if (keys.empty()) return library;

  std::sort(packages.begin(), packages.end());
  std::map<uint64_t, Found> found;
  std::set<std::pair<uint64_t, uint32_t>> known;
  for (const fs::path& path : packages) {
    try {
      read_package(path, keys, french, found, known);
    } catch (const std::exception& problem) {
      library.unread++;
      fprintf(stderr, "%s: %s\n", path.filename().string().c_str(), problem.what());
    }
  }
  for (auto& [id, entry] : found) {
    if (entry.game.name.empty()) continue;  // add-ons without their game
    library.games.push_back(std::move(entry.game));
  }
  return library;
}
