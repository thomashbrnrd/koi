#include "shell.h"

#import <Cocoa/Cocoa.h>
#import <GameController/GameController.h>
#import <IOSurface/IOSurface.h>
#import <WebKit/WebKit.h>

#include <thread>
#include <utility>

static NSString* text(const std::string& s) { return [NSString stringWithUTF8String:s.c_str()] ?: @""; }

static shell::Page page;
static NSWindow* window;
static WKWebView* web;
static NSTask* game;
static std::function<void()> game_opened;
static NSTask* task;                 // what Koï waits for
static NSArray<NSMenuItem*>* named;  // by name_menu; macOS adds others between them

// The game draws in images shared between processes, shown here by their number: the engine's front_sdl_metal.m.
@interface Stage : NSView
@end
static Stage* stage;  // the game's place, under the page

@implementation Stage {
  CALayer* picture;
}
- (void)layout {
  [super layout];
  if (!picture) {
    picture = [CALayer new];
    picture.actions = @{@"contents" : NSNull.null, @"bounds" : NSNull.null, @"position" : NSNull.null};  // no fading
    [self.layer addSublayer:picture];
  }
  picture.frame = self.bounds;
  const NSSize size = [self convertSizeToBacking:self.bounds.size];
  shell::tell_game("size " + std::to_string(int(size.width)) + " " + std::to_string(int(size.height)));
}

- (void)viewDidChangeBackingProperties {
  [super viewDidChangeBackingProperties];
  self.needsLayout = YES;
}

- (void)show:(uint32_t)number {
  picture.contents = number ? (__bridge_transfer id)IOSurfaceLookup(number) : nil;
}
@end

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
  for (NSString* change in @[ GCControllerDidConnectNotification, GCControllerDidDisconnectNotification ])
    [NSNotificationCenter.defaultCenter addObserverForName:change
                                                    object:nil
                                                     queue:NSOperationQueue.mainQueue
                                                usingBlock:^(NSNotification*) {
                                                  page.pads();
                                                }];
  NSMenu* menu = [NSMenu new];
  [menu addItemWithTitle:@"Hide Koï" action:@selector(hide:) keyEquivalent:@"h"];
  [menu addItemWithTitle:@"Full Screen" action:@selector(toggleFullScreen:) keyEquivalent:@"f"].keyEquivalentModifierMask =
      NSEventModifierFlagControl | NSEventModifierFlagCommand;
  [menu addItemWithTitle:@"Quit Koï" action:@selector(terminate:) keyEquivalent:@"q"];
  named = menu.itemArray;
  app.mainMenu = [NSMenu new];
  [app.mainMenu addItemWithTitle:@"Koï" action:nil keyEquivalent:@""].submenu = menu;

  WKWebViewConfiguration* setup = [WKWebViewConfiguration new];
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
  NSView* both = [[NSView alloc] initWithFrame:web.frame];
  stage = [[Stage alloc] initWithFrame:web.frame];
  stage.wantsLayer = YES;
  for (NSView* one in @[ stage, web ]) {
    one.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [both addSubview:one];
  }
  window.contentView = both;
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

void shell::play(const std::string& wave) {
  static NSMutableDictionary<NSData*, NSSound*>* ready = [NSMutableDictionary dictionary];
  static dispatch_queue_t queue = dispatch_queue_create("sounds", DISPATCH_QUEUE_SERIAL);  // starting one takes 14 ms
  NSData* bytes = [NSData dataWithBytes:wave.data() length:wave.size()];
  dispatch_async(queue, ^{
    NSSound* sound = ready[bytes] ?: (ready[bytes] = [[NSSound alloc] initWithData:bytes]);
    [sound stop];
    [sound play];
  });
}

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

void shell::name_menu(const std::vector<std::string>& names) {
  for (size_t i = 0; i < names.size(); i++) named[i].title = text(names[i]);
}

void shell::choose_folder(const std::vector<std::string>& words, std::function<void(const std::string&)> chosen) {
  NSOpenPanel* panel = [NSOpenPanel openPanel];
  panel.canChooseFiles = NO;
  panel.canChooseDirectories = YES;
  panel.message = text(words[0]);
  panel.prompt = text(words[1]);
  [panel beginSheetModalForWindow:window
                completionHandler:^(NSModalResponse answer) {
                  if (answer == NSModalResponseOK) chosen(panel.URL.path.UTF8String);
                }];
}

std::optional<std::string> shell::download(const std::string& address, const std::function<bool(double)>& told) {
  NSMutableURLRequest* request = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:text(address)]];
  request.timeoutInterval = 20;
  [request setValue:@"Mozilla/5.0" forHTTPHeaderField:@"User-Agent"];  // the default one names the app
  __block std::optional<std::string> bytes;
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  NSURLSessionDataTask* get = [NSURLSession.sharedSession dataTaskWithRequest:request
                                                            completionHandler:^(NSData* data, NSURLResponse* answer, NSError* error) {
                                                              if (!error && ((NSHTTPURLResponse*)answer).statusCode == 200)
                                                                bytes = std::string(static_cast<const char*>(data.bytes), data.length);
                                                              dispatch_semaphore_signal(done);
                                                            }];
  [get resume];
  while (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC)))
    if (told && !told(std::max(0.0, get.progress.fractionCompleted))) [get cancel];
  return bytes;
}

void shell::open_site(const std::string& address) { [NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:text(address)]]; }

static bool run_tool(NSString* tool, NSArray<NSString*>* words) {
  NSTask* mine = [NSTask new];
  mine.executableURL = [NSURL fileURLWithPath:tool];
  mine.arguments = words;
  mine.standardOutput = mine.standardError = NSFileHandle.fileHandleWithNullDevice;
  if (![mine launchAndReturnError:nil]) return false;
  [mine waitUntilExit];
  return mine.terminationStatus == 0;
}

std::string shell::update_file() { return "Koi-Mac.dmg"; }

bool shell::place_update(const std::string& file) {
  @autoreleasepool {
    NSFileManager* files = NSFileManager.defaultManager;
    NSURL* app = NSBundle.mainBundle.bundleURL;
    NSURL* fresh = [app.URLByDeletingLastPathComponent URLByAppendingPathComponent:@".Koi.new"];
    NSString* open = text(file + ".open");
    NSString* inside = [open stringByAppendingPathComponent:@"Koi.app"];
    [files removeItemAtURL:fresh error:nil];
    if (!run_tool(@"/usr/bin/hdiutil", @[ @"attach", text(file), @"-nobrowse", @"-readonly", @"-mountpoint", open ])) return false;
    const bool whole = run_tool(@"/usr/bin/codesign", @[ @"--verify", @"--strict", inside ]) && [files copyItemAtPath:inside
                                                                                                               toPath:fresh.path
                                                                                                                error:nil];
    run_tool(@"/usr/bin/hdiutil", @[ @"detach", @"-force", open ]);
    if (!whole || ![files replaceItemAtURL:app withItemAtURL:fresh backupItemName:nil options:0 resultingItemURL:nil error:nil]) {
      [files removeItemAtURL:fresh error:nil];
      return false;
    }
    NSString* wait = [NSString stringWithFormat:@"while kill -0 %d 2>/dev/null; do sleep 0.1; done; open \"$0\"", getpid()];
    return [NSTask launchedTaskWithExecutableURL:[NSURL fileURLWithPath:@"/bin/sh"]
                                       arguments:@[ @"-c", wait, app.path ]
                                           error:nil
                              terminationHandler:nil];
  }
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
      [line](const std::string& said) {
        if (!said.starts_with("frame ")) return line(said);
        [stage show:uint32_t(std::stoul(said.substr(6)))];
        if (game_opened) std::exchange(game_opened, nullptr)();
      },
      [ended](int) {
        game = nil;
        [stage show:0];
        ended();
      });
  stage.needsLayout = YES;  // the game waits for its size
}

void shell::tell_game(const std::string& line) {
  NSString* all = text(line + "\n");
  [[game.standardInput fileHandleForWriting] writeData:[all dataUsingEncoding:NSUTF8StringEncoding] error:nil];
}

void shell::stop_game() { [game terminate]; }

void shell::start(const std::vector<std::string>& words, std::function<void(const std::string&)> line, std::function<void(int)> ended) {
  task = launch(words, nil, line, ended);
}

std::string shell::resources() { return NSBundle.mainBundle.resourcePath.UTF8String; }

std::string shell::data() { return [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/Koi"].UTF8String; }
