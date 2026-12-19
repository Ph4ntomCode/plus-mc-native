// SPDX-License-Identifier: GPL-3.0-only
#import <AppKit/AppKit.h>
#import <AuthenticationServices/ASWebAuthenticationSession.h>

@interface PlusMCAnchor : NSObject <ASWebAuthenticationPresentationContextProviding>
@property(nonatomic, weak) NSWindow *window;
@end
@implementation PlusMCAnchor
- (ASPresentationAnchor)presentationAnchorForWebAuthenticationSession:(ASWebAuthenticationSession *)session {
  return self.window;
}
@end

// All session ownership stays on the main queue. A late callback from a cancelled
// window must never complete a newer request or call the Rust sender twice.
static ASWebAuthenticationSession *session;
static PlusMCAnchor *anchor;
static void *pending;
static unsigned long generation;
extern void popup_result(void *context, const char *url, int status);

static void finish(NSURL *url, int status) {
  void *sender = pending;
  pending = NULL;
  session = nil;
  anchor = nil;
  if (sender) popup_result(sender, url.absoluteString.UTF8String, status);
}

void popup_start(const char *address, void *sender) {
  NSURL *url = [NSURL URLWithString:[NSString stringWithUTF8String:address]];
  dispatch_async(dispatch_get_main_queue(), ^{
    NSWindow *window = NSApp.keyWindow ?: NSApp.mainWindow;
    if (!window || pending || !url) {
      popup_result(sender, NULL, 2);
      return;
    }
    pending = sender;
    unsigned long attempt = ++generation;
    anchor = [PlusMCAnchor new];
    anchor.window = window;
    session = [[ASWebAuthenticationSession alloc] initWithURL:url
        callbackURLScheme:@"msauth.dev.plusmc.launcher"
        completionHandler:^(NSURL *callback, NSError *error) {
      dispatch_async(dispatch_get_main_queue(), ^{
        if (generation == attempt && pending) {
          finish(callback, error ? (error.code == ASWebAuthenticationSessionErrorCodeCanceledLogin ? 1 : 2) : 0);
        }
      });
    }];
    session.presentationContextProvider = anchor;
    if (![session start]) finish(nil, 2);
  });
}

void popup_cancel(void) {
  dispatch_async(dispatch_get_main_queue(), ^{
    if (pending) {
      [session cancel];
      finish(nil, 1);
    }
  });
}

static bool choose_file(NSString *message, char *out, size_t capacity) {
  NSOpenPanel *panel = [NSOpenPanel openPanel];
  panel.message = message;
  panel.canChooseDirectories = NO;
  panel.allowsMultipleSelection = NO;
  if ([panel runModal] != NSModalResponseOK) return false;
  return [panel.URL.path getCString:out maxLength:capacity encoding:NSUTF8StringEncoding];
}

bool choose_public_key(char *out, size_t capacity) {
  return choose_file(@"Select the author's trusted public verification key", out, capacity);
}

bool choose_catalog(char *out, size_t capacity) {
  return choose_file(@"Select the signed mod catalog file", out, capacity);
}

bool choose_catalog_key(char *out, size_t capacity) {
  return choose_file(@"Select the catalog root public verification key", out, capacity);
}
