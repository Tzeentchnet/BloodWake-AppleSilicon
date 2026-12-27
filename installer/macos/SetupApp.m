/* "Blood Wake Setup": a window over setup.sh.
 *
 * The app carries the project's source in its Resources folder and runs
 * Resources/source/installer/macos/setup.sh with --progress json, one JSON
 * object per line. Everything that installs is in that script and
 * mac_setup.py, which can be run from Terminal as well.
 *
 *   --snapshot <file.png> <start|update|running|done|failed>
 *       draws that state of the window to a file and quits (for checking it)
 *   --test <install|uninstall> <disc or ""> <data folder> <app folder> <file.png>
 *       does what clicking the buttons would, in those folders, then draws the
 *       window to a file and quits with the script's exit code
 *   --iconset <folder>
 *       writes the icon's sizes for iconutil and quits (build_setup.py) */
#import <AppKit/AppKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include <signal.h>

static NSColor *rgb(unsigned v)
{
    return [NSColor colorWithSRGBRed:(v >> 16) / 255.0 green:(v >> 8 & 255) / 255.0
                                blue:(v & 255) / 255.0 alpha:1];
}

/* The project's own drawing: a low sun and three swells. */
static void draw_icon(CGFloat size)
{
    CGFloat u = size / 1024;
    NSBezierPath *tile = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(100 * u, 100 * u, 824 * u, 824 * u)
                                                         xRadius:186 * u yRadius:186 * u];
    [NSGraphicsContext saveGraphicsState];
    [tile addClip];
    [[[NSGradient alloc] initWithStartingColor:rgb(0x2a1030) endingColor:rgb(0xd8452f)]
        drawInRect:NSMakeRect(100 * u, 400 * u, 824 * u, 524 * u) angle:-90];
    [rgb(0xffd9a0) set];
    [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(372 * u, 420 * u, 280 * u, 280 * u)] fill];
    unsigned colours[] = {0x7a1f2b, 0x3d1230, 0x170b1f};
    for (int i = 0; i < 3; i++) {
        CGFloat y = (540 - 130 * i) * u, half = 206 * u, x = (100 - 70 * i) * u - half;
        NSBezierPath *swell = [NSBezierPath bezierPath];
        [swell moveToPoint:NSMakePoint(x, 0)];
        [swell lineToPoint:NSMakePoint(x, y)];
        for (int k = 0; k < 7; k++, x += half)
            [swell curveToPoint:NSMakePoint(x + half, y)
                  controlPoint1:NSMakePoint(x + half * 0.4, y + (k % 2 ? -62 : 62) * u)
                  controlPoint2:NSMakePoint(x + half * 0.6, y + (k % 2 ? -62 : 62) * u)];
        [swell lineToPoint:NSMakePoint(x, 0)];
        [swell closePath];
        [rgb(colours[i]) set];
        [swell fill];
    }
    [NSGraphicsContext restoreGraphicsState];
}

static BOOL write_icon(NSString *path, int pixels)
{
    NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:pixels
        pixelsHigh:pixels bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO
        colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:0 bitsPerPixel:0];
    [NSGraphicsContext saveGraphicsState];
    [NSGraphicsContext setCurrentContext:[NSGraphicsContext graphicsContextWithBitmapImageRep:rep]];
    draw_icon(pixels);
    [NSGraphicsContext restoreGraphicsState];
    return [[rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:path atomically:YES];
}

@interface Setup : NSObject <NSApplicationDelegate, NSWindowDelegate>
@end

@implementation Setup {
    NSWindow *_window;
    NSTextField *_intro, *_disc, *_status;
    NSButton *_choose, *_own, *_go, *_remove, *_log;
    NSProgressIndicator *_bar;
    NSString *_path, *_data, *_error;
    NSArray<NSString *> *_apps;
    NSTask *_task;
    NSMutableData *_unread;
    id<NSObject> _awake;
    BOOL _installed, _finished, _removing;
    NSArray<NSString *> *_test;
}

- (NSTextField *)label:(NSString *)text size:(CGFloat)size
{
    NSTextField *field = [NSTextField wrappingLabelWithString:text];
    field.font = [NSFont systemFontOfSize:size];
    field.selectable = NO;
    return field;
}

- (NSButton *)button:(NSString *)title action:(SEL)action
{
    return [NSButton buttonWithTitle:title target:self action:action];
}

- (void)build
{
    NSFileManager *files = [NSFileManager defaultManager];
    _data = _test ? _test[2] : [@"~/Library/Application Support/Blood Wake Recomp" stringByExpandingTildeInPath];
    /* Written when an install has finished; "{}" while the first one runs. */
    NSData *marker = [NSData dataWithContentsOfFile:[_data stringByAppendingPathComponent:@"bloodwake-setup.json"]];
    NSDictionary *record = marker ? [NSJSONSerialization JSONObjectWithData:marker options:0 error:NULL] : nil;
    _installed = [record isKindOfClass:[NSDictionary class]] && record[@"apps"] &&
                 [files fileExistsAtPath:[_data stringByAppendingPathComponent:@"game/disc/default.xbe"]];
    _unread = [NSMutableData new];

    _window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 600, 560)
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable
          backing:NSBackingStoreBuffered defer:NO];
    _window.title = @"Blood Wake Setup";
    _window.delegate = self;
    _window.releasedWhenClosed = NO;

    NSTextField *title = [self label:@"Blood Wake for Apple Silicon" size:22];
    title.font = [NSFont systemFontOfSize:22 weight:NSFontWeightSemibold];
    _intro = [self label:@"" size:13];

    NSString *terms = [[NSBundle mainBundle] pathForResource:@"disclaimer" ofType:@"txt"];
    NSScrollView *scroll = [NSTextView scrollableTextView];
    NSTextView *text = scroll.documentView;
    text.string = [NSString stringWithContentsOfFile:terms encoding:NSUTF8StringEncoding error:NULL] ?: @"";
    text.editable = NO;
    text.font = [NSFont systemFontOfSize:12];
    text.textColor = [NSColor labelColor];
    text.textContainerInset = NSMakeSize(6, 8);
    scroll.borderType = NSBezelBorder;

    _own = [NSButton checkboxWithTitle:@"I own Blood Wake and made this copy from my own disc"
                                target:self action:@selector(refresh)];
    _choose = [self button:@"Choose…" action:@selector(choose)];
    _disc = [NSTextField labelWithString:@""];
    _disc.lineBreakMode = NSLineBreakByTruncatingMiddle;
    [_disc setContentCompressionResistancePriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
    NSStackView *pick = [NSStackView stackViewWithViews:@[[NSTextField labelWithString:@"Your copy:"], _choose, _disc]];

    _bar = [NSProgressIndicator new];
    _bar.indeterminate = NO;
    _bar.maxValue = 100;
    _status = [self label:@"" size:12];
    _status.selectable = YES;
    _status.maximumNumberOfLines = 6;

    _remove = [self button:@"Uninstall…" action:@selector(uninstall)];
    _log = [self button:@"Show Logs" action:@selector(show_logs)];
    _go = [self button:@"Install" action:@selector(go)];
    _go.keyEquivalent = @"\r";
    NSView *gap = [NSView new];
    [gap setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
    NSStackView *buttons = [NSStackView stackViewWithViews:@[_remove, _log, gap, _go]];

    NSArray<NSView *> *rows = @[title, _intro, scroll, _own, pick, _bar, _status, buttons];
    NSStackView *all = [NSStackView stackViewWithViews:rows];
    all.orientation = NSUserInterfaceLayoutOrientationVertical;
    all.alignment = NSLayoutAttributeLeading;
    all.spacing = 12;
    all.edgeInsets = NSEdgeInsetsMake(20, 24, 20, 24);
    for (NSView *row in rows)
        [row.widthAnchor constraintEqualToConstant:552].active = YES;
    [scroll.heightAnchor constraintGreaterThanOrEqualToConstant:170].active = YES;
    [_status.heightAnchor constraintGreaterThanOrEqualToConstant:32].active = YES;
    [scroll setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationVertical];
    _window.contentView = all;
    [_window center];
    [self refresh];
}

/* What the window says and allows, from what is known now. */
- (void)refresh
{
    BOOL busy = _task != nil, own = _own.state == NSControlStateValueOn;
    if (busy)
        _intro.stringValue = _removing ? @"Removing Blood Wake…"
            : @"This takes a few minutes, longer on a slow connection. You can use your Mac meanwhile, but don't close its lid.";
    else if (_finished)
        _intro.stringValue = _removing
            ? @"Blood Wake is no longer on this Mac. Your saves and settings were kept."
            : @"“Blood Wake” is the game as it shipped. “Blood Wake Remastered” is smoother and sharper, with bugs "
              @"fixed. Play with the keyboard; press F1 in the game for settings.";
    else
        _intro.stringValue = _installed
            ? @"Blood Wake is already installed. Update builds this version from the copy you installed. You don't "
              @"need your disc image, and your saves and settings are kept."
            : @"This builds the game on your Mac from your own North American Xbox copy. Choose the disc image, or a "
              @"folder with the disc's files. It needs about 3.4 GB of space and an internet connection.";
    _disc.stringValue = _path ? [_path stringByAbbreviatingWithTildeInPath]
                      : _finished && _removing ? @"removed"
                      : _installed ? @"the one already installed" : @"none chosen";
    _disc.textColor = _path || _installed ? [NSColor labelColor] : [NSColor secondaryLabelColor];
    _own.enabled = _choose.enabled = !busy && !_finished;
    _bar.hidden = !busy;
    _remove.hidden = !_installed || busy || _finished;
    _log.hidden = !_error;
    _go.title = busy ? @"Stop" : _finished ? (_removing ? @"Quit" : @"Show the Apps")
              : _installed ? @"Update" : @"Install";
    _go.enabled = busy ? !_removing : _finished || (own && (_path || _installed));
    _status.textColor = _error ? [NSColor systemRedColor] : [NSColor secondaryLabelColor];
    if (_error)
        _status.stringValue = _error;
}

- (void)choose
{
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    panel.canChooseDirectories = YES;
    panel.message = @"Choose your disc image, or the folder that has default.xbe in it";
    panel.prompt = @"Choose";
    [panel beginSheetModalForWindow:_window completionHandler:^(NSModalResponse answer) {
        if (answer == NSModalResponseOK) {
            self->_path = panel.URL.path;
            self->_error = nil;
            self->_status.stringValue = @"";
            [self refresh];
        }
    }];
}

- (void)go
{
    if (_task) {
        [self ask_to_stop:nil];
    } else if (_finished) {
        if (_removing)
            [NSApp terminate:nil];
        NSMutableArray<NSURL *> *urls = [NSMutableArray new];
        for (NSString *app in _apps)
            [urls addObject:[NSURL fileURLWithPath:app]];
        [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:urls];
    } else {
        _removing = NO;
        NSArray *disc = _path ? @[@"--disc", _path] : @[];
        [self run:[@[@"--own-the-game"] arrayByAddingObjectsFromArray:disc]];
    }
}

- (void)uninstall
{
    NSAlert *alert = [NSAlert new];
    alert.messageText = @"Uninstall Blood Wake?";
    alert.informativeText = @"This deletes both apps, the installed copy of the game's files and the build tools. "
                            @"Your saves, settings and disc image are kept.";
    [alert addButtonWithTitle:@"Uninstall"].hasDestructiveAction = YES;
    [alert addButtonWithTitle:@"Cancel"];
    [alert beginSheetModalForWindow:_window completionHandler:^(NSModalResponse answer) {
        if (answer == NSAlertFirstButtonReturn) {
            self->_removing = YES;
            [self run:@[@"--uninstall"]];
        }
    }];
}

- (void)show_logs
{
    NSString *logs = [_data stringByAppendingPathComponent:@"work/logs"];
    BOOL there = [[NSFileManager defaultManager] fileExistsAtPath:logs];
    [[NSWorkspace sharedWorkspace] openURL:[NSURL fileURLWithPath:there ? logs : _data]];
}

- (void)ask_to_stop:(void (^)(void))after
{
    NSAlert *alert = [NSAlert new];
    alert.messageText = _removing ? @"Stop removing Blood Wake?" : @"Stop the installation?";
    alert.informativeText = @"You can start it again later.";
    [alert addButtonWithTitle:@"Stop"];
    [alert addButtonWithTitle:@"Continue"];
    [alert beginSheetModalForWindow:_window completionHandler:^(NSModalResponse answer) {
        if (answer != NSAlertFirstButtonReturn)
            return;
        [self->_task terminate];
        if (after)
            after();
    }];
}

- (void)run:(NSArray<NSString *> *)args
{
    NSTask *task = [NSTask new];
    NSPipe *out = [NSPipe pipe];
    NSString *script = [[NSBundle mainBundle].resourcePath
                        stringByAppendingPathComponent:@"source/installer/macos/setup.sh"];
    task.executableURL = [NSURL fileURLWithPath:@"/bin/bash"];
    task.arguments = [@[script, @"--progress", @"json"] arrayByAddingObjectsFromArray:args];
    if (_test)
        task.arguments = [task.arguments arrayByAddingObjectsFromArray:@[@"--data-dir", _data, @"--app-dir", _test[3]]];
    task.standardInput = [NSFileHandle fileHandleWithNullDevice];
    task.standardOutput = out;
    task.standardError = [NSFileHandle fileHandleWithNullDevice];
    _error = nil;
    _unread.length = 0;
    _bar.doubleValue = 0;
    _status.stringValue = @"Starting…";

    dispatch_group_t ended = dispatch_group_create();
    dispatch_group_enter(ended);
    out.fileHandleForReading.readabilityHandler = ^(NSFileHandle *handle) {
        NSData *data = handle.availableData;
        if (!data.length) {
            handle.readabilityHandler = nil;
            dispatch_group_leave(ended);
            return;
        }
        dispatch_async(dispatch_get_main_queue(), ^{ [self read:data]; });
    };
    dispatch_group_enter(ended);
    task.terminationHandler = ^(NSTask *done) { (void)done; dispatch_group_leave(ended); };
    NSError *problem = nil;
    if (![task launchAndReturnError:&problem]) {
        out.fileHandleForReading.readabilityHandler = nil;
        _error = problem.localizedDescription;
        [self refresh];
        return;
    }
    _task = task;
    _awake = [[NSProcessInfo processInfo] beginActivityWithOptions:NSActivityUserInitiated
                                                            reason:@"Building Blood Wake"];
    dispatch_group_notify(ended, dispatch_get_main_queue(), ^{ [self ended:task.terminationStatus]; });
    [self refresh];
}

- (void)read:(NSData *)data
{
    [_unread appendData:data];
    for (;;) {
        const char *start = _unread.bytes, *end = _unread.length ? memchr(start, '\n', _unread.length) : NULL;
        if (!end)
            return;
        NSData *line = [_unread subdataWithRange:NSMakeRange(0, (NSUInteger)(end - start))];
        [_unread replaceBytesInRange:NSMakeRange(0, line.length + 1) withBytes:NULL length:0];
        NSDictionary *said = [NSJSONSerialization JSONObjectWithData:line options:0 error:NULL];
        if (![said isKindOfClass:[NSDictionary class]] || ![said[@"msg"] isKindOfClass:[NSString class]]
            || ![said[@"msg"] length])
            continue;
        NSString *msg = said[@"msg"];
        if (said[@"error"]) {
            _error = msg;
            if ([said[@"need"] isEqual:@"tools"])
                [self offer_tools];
        } else {
            _bar.doubleValue = [said[@"pct"] doubleValue];
            _status.stringValue = [NSString stringWithFormat:@"%@%@%@", [msg substringToIndex:1].uppercaseString,
                                   [msg substringFromIndex:1], [msg hasSuffix:@"."] ? @"" : @"."];
            if ([said[@"apps"] isKindOfClass:[NSArray class]])
                _apps = said[@"apps"];
        }
    }
}

- (void)offer_tools
{
    _error = @"Apple's Command Line Tools are needed. When they are installed, click Install again.";
    NSAlert *alert = [NSAlert new];
    alert.messageText = @"Apple's Command Line Tools are needed";
    alert.informativeText = @"They are free, and they build the game on your Mac. macOS will ask you to install them. "
                            @"When it has finished, come back here and click Install again.";
    [alert addButtonWithTitle:@"Install the Tools…"];
    [alert addButtonWithTitle:@"Not Now"];
    [alert beginSheetModalForWindow:_window completionHandler:^(NSModalResponse answer) {
        if (answer == NSAlertFirstButtonReturn)
            [NSTask launchedTaskWithExecutableURL:[NSURL fileURLWithPath:@"/usr/bin/xcode-select"]
                                        arguments:@[@"--install"] error:NULL terminationHandler:nil];
    }];
}

- (void)ended:(int)code
{
    _task = nil;
    if (_awake)
        [[NSProcessInfo processInfo] endActivity:_awake];
    _awake = nil;
    _finished = code == 0;
    if (code == 130 || code == SIGTERM)
        _error = @"Stopped. Nothing you already had was changed; you can start again when you like.";
    else if (code && !_error)
        _error = [NSString stringWithFormat:@"Setup stopped without saying why (code %d).", code];
    [self refresh];
    if (_test) {
        [self draw:_test[4]];
        exit(code);
    }
    if (!_window.isKeyWindow)
        [NSApp requestUserAttention:NSInformationalRequest];
}

- (BOOL)windowShouldClose:(NSWindow *)window
{
    (void)window;
    [NSApp terminate:nil];
    return NO;
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)app
{
    (void)app;
    if (!_task)
        return NSTerminateNow;
    [self ask_to_stop:^{ [NSApp terminate:nil]; }];
    return NSTerminateCancel;
}

- (void)applicationDidFinishLaunching:(NSNotification *)note
{
    (void)note;
    [self build];
    if (_test) {
        _own.state = NSControlStateValueOn;
        _path = _test[1].length ? _test[1] : nil;
        _removing = [_test[0] isEqual:@"uninstall"];
        _removing ? [self run:@[@"--uninstall"]] : [self go];
        return;
    }
    [_window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}

- (BOOL)draw:(NSString *)path
{
    NSView *frame = _window.contentView.superview;
    [frame layoutSubtreeIfNeeded];
    NSBitmapImageRep *rep = [frame bitmapImageRepForCachingDisplayInRect:frame.bounds];
    [frame cacheDisplayInRect:frame.bounds toBitmapImageRep:rep];
    return [[rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:path atomically:YES];
}

- (void)test:(NSArray<NSString *> *)what
{
    _test = what;
}

/* The states a check wants to see, without doing anything. */
- (BOOL)snapshot:(NSString *)path state:(NSString *)state
{
    [self build];
    _installed = [state isEqual:@"update"];
    if (![state isEqual:@"start"] && !_installed) {
        _path = @"/Volumes/Discs/my copy of the game.iso";
        _own.state = NSControlStateValueOn;
    }
    if ([state isEqual:@"running"]) {
        _task = [NSTask new];
        _bar.doubleValue = 46;
        _status.stringValue = @"Translating the game's code: disasm (212 s).";
    }
    if ([state isEqual:@"done"]) {
        _finished = YES;
        _status.stringValue = @"Blood Wake is ready in /Applications (12 min).";
    }
    if ([state isEqual:@"failed"])
        _error = @"This isn't an unmodified retail copy of Blood Wake (Xbox retail, North America): 1 file differs "
                 @"from the retail disc. Only an unmodified copy of the supported version works.";
    [self refresh];
    BOOL drawn = [self draw:path];
    _task = nil;
    return drawn;
}
@end

static void add_menu(void)
{
    NSMenu *bar = [NSMenu new], *app = [NSMenu new], *edit = [[NSMenu alloc] initWithTitle:@"Edit"];
    [app addItemWithTitle:@"Hide Blood Wake Setup" action:@selector(hide:) keyEquivalent:@"h"];
    [app addItem:[NSMenuItem separatorItem]];
    [app addItemWithTitle:@"Quit Blood Wake Setup" action:@selector(terminate:) keyEquivalent:@"q"];
    [edit addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
    [edit addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
    for (NSMenu *menu in @[app, edit]) {
        NSMenuItem *item = [NSMenuItem new];
        item.submenu = menu;
        [bar addItem:item];
    }
    NSApp.mainMenu = bar;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc == 3 && !strcmp(argv[1], "--iconset")) {
            for (int points = 16; points <= 512; points *= 2)
                for (int scale = 1; scale <= 2; scale++)
                    if (!write_icon([NSString stringWithFormat:@"%s/icon_%dx%d%s.png", argv[2], points, points,
                                     scale == 2 ? "@2x" : ""], points * scale))
                        return 1;
            return 0;
        }
        [NSApplication sharedApplication];
        Setup *setup = [Setup new];
        if (argc == 4 && !strcmp(argv[1], "--snapshot"))
            return [setup snapshot:@(argv[2]) state:@(argv[3])] ? 0 : 1;
        if (argc == 7 && !strcmp(argv[1], "--test"))
            [setup test:@[@(argv[2]), @(argv[3]), @(argv[4]), @(argv[5]), @(argv[6])]];
        else
            [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        add_menu();
        NSApp.delegate = setup;
        [NSApp run];
    }
    return 0;
}
