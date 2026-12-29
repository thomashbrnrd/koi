// What differs from one system to another: the window with the web page in it, and a few services.
#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace shell {

struct Page {
  std::function<std::optional<std::string>(const std::string&)> file;  // the bytes at an address of the page
  std::function<void(const std::string&)> message;                     // sent by the page
  std::function<void(bool)> fullscreen;                                // entered or left, whoever asked
  std::function<void()> pads;                                          // a controller came or went
};

void run(const Page& page);  // until the player quits
void quit();
std::vector<std::string> pads();           // the names of the controllers; the page only knows those that have been used
void script(const std::string& code);      // runs it in the page
void on_main(std::function<void()> work);  // the only one to call from another thread
void set_fullscreen(bool on);
void play(const std::string& wave);                     // a short sound, as the bytes of a WAV file
void name_menu(const std::vector<std::string>& names);  // the system's menu: hide, full screen, quit
void choose_folder(const std::vector<std::string>& words,
                   std::function<void(const std::string&)> chosen);  // words: what to do, the button; not called if the player gives up
// Waits: not on the main thread. told: the part done so far, 0 to 1, now and then; false gives up.
std::optional<std::string> download(const std::string& address, const std::function<bool(double)>& told = {});
void open_site(const std::string& address);  // in the browser

// Koï's own update: the file given to players for this system ("": the player gets it from the site), and what puts it in place of
// this Koï, to open once this one has quit. false: nothing has changed. Not on the main thread.
std::string update_file();
bool place_update(const std::string& file);

// A game: the engine's program, run in `folder`. One at a time. Its picture is under the page, which shows it by being transparent.
void open_game(const std::vector<std::string>& words, const std::string& folder, const std::map<std::string, std::string>& settings,
               std::function<void()> opened, std::function<void(const std::string&)> line, std::function<void()> ended);
void tell_game(const std::string& line);
void stop_game();

// A program that Koï waits for, line by line, and stops when the player quits.
void start(const std::vector<std::string>& words, std::function<void(const std::string&)> line, std::function<void(int)> ended);

std::string resources();  // the folder of what comes with the app
std::string data();       // the one of what it keeps

}  // namespace shell
