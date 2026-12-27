// What differs from one system to another: the window with the web page in it, and a few services.
#pragma once

#include <functional>
#include <optional>
#include <string>

namespace shell {

struct Page {
  std::function<std::optional<std::string>(const std::string&)> file;  // the bytes at an address of the page
  std::function<void(const std::string&)> message;                     // sent by the page
  std::function<void(bool)> fullscreen;                                // entered or left, whoever asked
};

void run(const Page& page);  // until the player quits
void quit();
void script(const std::string& code);      // runs it in the page
void on_main(std::function<void()> work);  // the only one to call from another thread
void set_fullscreen(bool on);
void choose_folder(std::function<void(const std::string&)> chosen);  // not called if the player gives up
std::optional<std::string> download(const std::string& address);     // waits: not on the main thread
std::string resources();                                             // the folder of what comes with the app
std::string data();                                                  // the one of what it keeps

}  // namespace shell
