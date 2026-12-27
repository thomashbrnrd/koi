#include "shell.h"

#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>

static NSString* text(const std::string& s) { return [NSString stringWithUTF8String:s.c_str()] ?: @""; }

static shell::Page page;
static NSWindow* window;
static WKWebView* web;

@interface Host : NSObject <NSApplicationDelegate, NSWindowDelegate, WKScriptMessageHandler, WKURLSchemeHandler>
@end

@implementation Host
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)app {
  return YES;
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

std::string shell::resources() { return NSBundle.mainBundle.resourcePath.UTF8String; }

std::string shell::data() { return [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/Koi"].UTF8String; }
