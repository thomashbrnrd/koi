#include "shell.h"

#import <Cocoa/Cocoa.h>
#import <GameController/GameController.h>
#import <WebKit/WebKit.h>

#include <thread>

static NSString* text(const std::string& s) { return [NSString stringWithUTF8String:s.c_str()] ?: @""; }

static shell::Page page;
static NSWindow* window;
static WKWebView* web;
static NSTask* game;
static std::function<void()> game_opened;
static NSTask* task;  // what Koï waits for

void shell::come_back() {
  [window makeKeyAndOrderFront:nil];
  [NSApp activateIgnoringOtherApps:YES];
}

@interface Host : NSObject <NSApplicationDelegate, NSWindowDelegate, WKScriptMessageHandler, WKURLSchemeHandler>
@end

@implementation Host
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)app {
  return YES;
}

- (void)applicationWillTerminate:(NSNotification*)note {
  [task terminate];
  [game terminate];
}

// macOS wants Koï to hand the front over to the game.
- (void)applicationOpened:(NSNotification*)note {
  NSRunningApplication* opened = note.userInfo[NSWorkspaceApplicationKey];
  if (!game || opened.processIdentifier != game.processIdentifier) return;
  shell::show_game();
  game_opened();
}

- (void)windowDidEnterFullScreen:(NSNotification*)note {
  page.fullscreen(true);
}

- (void)windowDidExitFullScreen:(NSNotification*)note {
  page.fullscreen(false);
}

- (void)userContentController:(WKUserContentController*)controller didReceiveScriptMessage:(WKScriptMessage*)message {
  if ([message.body isKindOfClass:NSString.class]) page.message([message.body UTF8String]);
}

- (void)webView:(WKWebView*)view startURLSchemeTask:(id<WKURLSchemeTask>)task {
  NSURL* url = task.request.URL;
  const auto data = page.file(url.path.UTF8String ?: "");
  NSDictionary* types = @{@"html" : @"text/html; charset=utf-8", @"css" : @"text/css", @"js" : @"text/javascript", @"jpg" : @"image/jpeg"};
  NSDictionary* headers = @{@"Content-Type" : types[url.pathExtension] ?: @"application/octet-stream", @"Cache-Control" : @"no-store"};
  [task didReceiveResponse:[[NSHTTPURLResponse alloc] initWithURL:url statusCode:data ? 200 : 404 HTTPVersion:nil headerFields:headers]];
  if (data) [task didReceiveData:[NSData dataWithBytes:data->data() length:data->size()]];
  [task didFinish];
}

- (void)webView:(WKWebView*)view stopURLSchemeTask:(id<WKURLSchemeTask>)task {
}
@end

void shell::run(const Page& the_page) {
  page = the_page;
  NSApplication* app = NSApplication.sharedApplication;
  app.activationPolicy = NSApplicationActivationPolicyRegular;
  static Host* host = [Host new];
  app.delegate = host;
  [NSWorkspace.sharedWorkspace.notificationCenter addObserver:host
                                                     selector:@selector(applicationOpened:)
                                                         name:NSWorkspaceDidLaunchApplicationNotification
                                                       object:nil];
  for (NSString* change in @[ GCControllerDidConnectNotification, GCControllerDidDisconnectNotification ])
    [NSNotificationCenter.defaultCenter addObserverForName:change
                                                    object:nil
                                                     queue:NSOperationQueue.mainQueue
                                                usingBlock:^(NSNotification*) {
                                                  page.pads();
                                                }];
  NSMenu* menu = [NSMenu new];
  [menu addItemWithTitle:@"Masquer Koï" action:@selector(hide:) keyEquivalent:@"h"];
  [menu addItemWithTitle:@"Plein écran" action:@selector(toggleFullScreen:) keyEquivalent:@"f"].keyEquivalentModifierMask =
      NSEventModifierFlagControl | NSEventModifierFlagCommand;
  [menu addItemWithTitle:@"Quitter Koï" action:@selector(terminate:) keyEquivalent:@"q"];
  app.mainMenu = [NSMenu new];
  [app.mainMenu addItemWithTitle:@"Koï" action:nil keyEquivalent:@""].submenu = menu;

  WKWebViewConfiguration* setup = [WKWebViewConfiguration new];
  setup.mediaTypesRequiringUserActionForPlayback = WKAudiovisualMediaTypeNone;  // a controller's button is not a click
  [setup setURLSchemeHandler:host forURLScheme:@"koi"];
  [setup.userContentController addScriptMessageHandler:host name:@"koi"];
  window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 1280, 760)
                                       styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable |
                                                 NSWindowStyleMaskResizable | NSWindowStyleMaskFullSizeContentView
                                         backing:NSBackingStoreBuffered
                                           defer:NO];
  window.title = @"Koï";
  window.titleVisibility = NSWindowTitleHidden;
  window.titlebarAppearsTransparent = YES;
  window.contentMinSize = NSMakeSize(800, 500);
  window.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
  window.delegate = host;
  window.releasedWhenClosed = NO;
  web = [[WKWebView alloc] initWithFrame:window.contentView.bounds configuration:setup];
  [web setValue:@NO forKey:@"drawsBackground"];  // no white flash before the page
  window.contentView = web;
  [web loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:@"koi://app/index.html"]]];
  [window center];
  [window makeKeyAndOrderFront:nil];
  [window makeFirstResponder:web];
  dispatch_async(dispatch_get_main_queue(), ^{
    [app activate];
  });
  [app run];
}

void shell::quit() { [NSApp terminate:nil]; }

std::vector<std::string> shell::pads() {
  std::vector<std::string> names;
  for (GCController* one in GCController.controllers)
    if (one.extendedGamepad) {
      one.playerIndex = GCControllerPlayerIndex(names.size() < 4 ? names.size() : GCControllerPlayerIndexUnset);  // its light
      names.push_back((one.vendorName ?: @"").UTF8String);
    }
  return names;
}

void shell::script(const std::string& code) { [web evaluateJavaScript:text(code) completionHandler:nil]; }

void shell::on_main(std::function<void()> work) {
  dispatch_async(dispatch_get_main_queue(), ^{
    work();
  });
}

void shell::set_fullscreen(bool on) {
  if (bool(window.styleMask & NSWindowStyleMaskFullScreen) != on) [window toggleFullScreen:nil];
}

void shell::choose_folder(std::function<void(const std::string&)> chosen) {
  NSOpenPanel* panel = [NSOpenPanel openPanel];
  panel.canChooseFiles = NO;
  panel.canChooseDirectories = YES;
  panel.message = @"Choisis le dossier qui contient tes jeux";
  panel.prompt = @"Choisir";
  [panel beginSheetModalForWindow:window
                completionHandler:^(NSModalResponse answer) {
                  if (answer == NSModalResponseOK) chosen(panel.URL.path.UTF8String);
                }];
}

std::optional<std::string> shell::download(const std::string& address) {
  NSMutableURLRequest* request = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:text(address)]];
  request.timeoutInterval = 20;
  [request setValue:@"Mozilla/5.0" forHTTPHeaderField:@"User-Agent"];  // the default one names the app
  __block std::optional<std::string> bytes;
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  [[NSURLSession.sharedSession dataTaskWithRequest:request
                                 completionHandler:^(NSData* data, NSURLResponse* answer, NSError* error) {
                                   if (!error && ((NSHTTPURLResponse*)answer).statusCode == 200)
                                     bytes = std::string(static_cast<const char*>(data.bytes), data.length);
                                   dispatch_semaphore_signal(done);
                                 }] resume];
  dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
  return bytes;
}

// `line` for each one it prints, then `ended`; nil if it cannot start.
static NSTask* launch(const std::vector<std::string>& words, void (^setup)(NSTask*), std::function<void(const std::string&)> line,
                      std::function<void(int)> ended) {
  NSMutableArray* arguments = [NSMutableArray new];
  for (size_t i = 1; i < words.size(); i++) [arguments addObject:text(words[i])];
  NSTask* mine = [NSTask new];
  mine.executableURL = [NSURL fileURLWithPath:text(words[0])];
  mine.arguments = arguments;
  NSPipe* pipe = [NSPipe pipe];
  mine.standardOutput = pipe;
  if (setup) setup(mine);
  if (![mine launchAndReturnError:nil]) {
    ended(-1);
    return nil;
  }
  std::thread([mine, pipe, line, ended] {
    FILE* out = fdopen(dup(pipe.fileHandleForReading.fileDescriptor), "r");
    char* text = nullptr;
    size_t room = 0;
    for (ssize_t size; (size = getline(&text, &room, out)) > 0;)
      shell::on_main([line, words = std::string(text, size - (text[size - 1] == '\n'))] { line(words); });
    free(text);
    fclose(out);
    [mine waitUntilExit];
    shell::on_main([mine, ended] { ended(mine.terminationStatus); });
  }).detach();
  return mine;
}

void shell::open_game(const std::vector<std::string>& words, const std::string& folder, const std::map<std::string, std::string>& settings,
                      std::function<void()> opened, std::function<void(const std::string&)> line, std::function<void()> ended) {
  game_opened = std::move(opened);
  game = launch(
      words,
      ^(NSTask* mine) {
        mine.currentDirectoryURL = [NSURL fileURLWithPath:text(folder)];
        NSMutableDictionary* environment = [NSProcessInfo.processInfo.environment mutableCopy];
        for (const auto& [name, value] : settings) environment[text(name)] = text(value);
        mine.environment = environment;
        mine.standardInput = [NSPipe pipe];
        NSString* log = text(folder + "/log.txt");
        [NSFileManager.defaultManager createFileAtPath:log contents:nil attributes:nil];
        mine.standardError = [NSFileHandle fileHandleForWritingAtPath:log];
      },
      line,
      [ended](int) {
        game = nil;
        come_back();
        // macOS closes the game's full screen a moment later, and shows the desktop
        for (const int wait : {1, 2, 3})
          dispatch_after(dispatch_time(DISPATCH_TIME_NOW, wait * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            if (!game && !window.onActiveSpace) come_back();
          });
        ended();
      });
}

void shell::tell_game(const std::string& line) {
  NSString* all = text(line + "\n");
  [[game.standardInput fileHandleForWriting] writeData:[all dataUsingEncoding:NSUTF8StringEncoding] error:nil];
}

void shell::show_game() {
  NSRunningApplication* one = [NSRunningApplication runningApplicationWithProcessIdentifier:game.processIdentifier];
  if (!one) return;
  [NSApp yieldActivationToApplication:one];
  [one activateFromApplication:NSRunningApplication.currentApplication options:0];
}

void shell::stop_game() { [game terminate]; }

void shell::start(const std::vector<std::string>& words, std::function<void(const std::string&)> line, std::function<void(int)> ended) {
  task = launch(words, nil, line, ended);
}

std::string shell::resources() { return NSBundle.mainBundle.resourcePath.UTF8String; }

std::string shell::data() { return [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/Koi"].UTF8String; }
