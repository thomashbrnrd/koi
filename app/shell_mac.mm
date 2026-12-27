#include "shell.h"

#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>

#include <thread>

static NSString* text(const std::string& s) { return [NSString stringWithUTF8String:s.c_str()] ?: @""; }

static shell::Page page;
static NSWindow* window;
static WKWebView* web;
static NSString* game;  // the last one opened: its bundle's identifier
static std::function<void()> game_opened;
static NSTask* task;

static void come_back() {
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
}

// The game's app starts a second program, the game itself: macOS wants Koï to hand the front over to it.
- (void)applicationOpened:(NSNotification*)note {
  NSRunningApplication* opened = note.userInfo[NSWorkspaceApplicationKey];
  if (![opened.bundleIdentifier isEqual:game] || ![opened.executableURL.lastPathComponent isEqual:@"dmhost"]) return;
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

std::string shell::game_of(const std::string& app) {
  NSDictionary* facts = [NSDictionary dictionaryWithContentsOfFile:[text(app) stringByAppendingPathComponent:@"Contents/Info.plist"]];
  NSString* title = facts[@"DMTitleID"];
  return [title isKindOfClass:NSString.class] ? title.lowercaseString.UTF8String : "";
}

void shell::open_game(const std::string& app, const std::map<std::string, std::string>& settings, std::function<void()> opened,
                      std::function<void()> ended) {
  game_opened = std::move(opened);
  NSMutableDictionary* environment = [NSMutableDictionary new];
  for (const auto& [name, value] : settings) environment[text(name)] = text(value);
  NSWorkspaceOpenConfiguration* setup = [NSWorkspaceOpenConfiguration configuration];
  setup.environment = environment;
  game = [NSBundle bundleWithPath:text(app)].bundleIdentifier;
  [NSWorkspace.sharedWorkspace
      openApplicationAtURL:[NSURL fileURLWithPath:text(app)]
             configuration:setup
         completionHandler:^(NSRunningApplication* launcher, NSError* error) {
           on_main([=] {
             if (error) [NSApp presentError:error];
             if (!launcher) return ended();
             static dispatch_source_t exit;
             exit = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, launcher.processIdentifier, DISPATCH_PROC_EXIT,
                                           dispatch_get_main_queue());
             dispatch_source_set_event_handler(exit, ^{
               dispatch_source_cancel(exit);
               come_back();
               // macOS closes the game's full screen a moment later, and shows the desktop
               for (const int wait : {1, 2, 3})
                 dispatch_after(dispatch_time(DISPATCH_TIME_NOW, wait * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
                   if (!game && !window.onActiveSpace) come_back();
                 });
               game = nil;
               ended();
             });
             dispatch_resume(exit);
           });
         }];
}

void shell::show_game() {
  for (NSRunningApplication* one in [NSRunningApplication runningApplicationsWithBundleIdentifier:game]) {
    [NSApp yieldActivationToApplication:one];
    [one activateFromApplication:NSRunningApplication.currentApplication options:0];
  }
}

void shell::stop_game() {
  for (NSRunningApplication* one in [NSRunningApplication runningApplicationsWithBundleIdentifier:game]) [one terminate];
}

void shell::start(const std::vector<std::string>& words, std::function<void(const std::string&)> line, std::function<void(int)> ended) {
  NSMutableArray* arguments = [NSMutableArray new];
  for (size_t i = 1; i < words.size(); i++) [arguments addObject:text(words[i])];
  task = [NSTask new];
  task.executableURL = [NSURL fileURLWithPath:text(words[0])];
  task.arguments = arguments;
  NSPipe* pipe = [NSPipe pipe];
  task.standardOutput = pipe;
  NSTask* mine = task;
  if (![mine launchAndReturnError:nil]) return ended(-1);
  std::thread([mine, pipe, line, ended] {
    FILE* out = fdopen(dup(pipe.fileHandleForReading.fileDescriptor), "r");
    char* text = nullptr;
    size_t room = 0;
    for (ssize_t size; (size = getline(&text, &room, out)) > 0;)
      on_main([line, words = std::string(text, size - (text[size - 1] == '\n'))] { line(words); });
    free(text);
    fclose(out);
    [mine waitUntilExit];
    on_main([mine, ended] { ended(mine.terminationStatus); });
  }).detach();
}

std::string shell::resources() { return NSBundle.mainBundle.resourcePath.UTF8String; }

std::string shell::data() { return [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/Koi"].UTF8String; }
