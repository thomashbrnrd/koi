// Reads the player's games: their names, versions and icons, from the .nsp files themselves.
#pragma once

#include <filesystem>
#include <string>
#include <vector>

struct Game {
  std::string id;  // the application's, 16 hexadecimal digits
  std::string name, publisher, version;
  std::string icon;   // a JPEG
  uint64_t size = 0;  // of all its files
  int extras = 0;     // add-on contents
  bool base = false;  // false: only an update or add-ons were found
};

struct Library {
  bool keys = false;  // the console's keys were found
  std::vector<Game> games;
  int unread = 0;  // files that are damaged, or whose key is missing
};

Library find_games(const std::vector<std::filesystem::path>& folders);
