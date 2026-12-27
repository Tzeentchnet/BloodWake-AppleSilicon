/* What "Blood Wake" and "Blood Wake Remastered" run when they are opened.
 *
 * The game takes its switches from the environment and says why it stopped on
 * standard error, and neither exists for a program opened from the Finder. So
 * this sets the switches listed in the app's Info.plist (one that is already
 * set wins), starts the game beside it with its messages going to a log, and
 * shows the last of them if it stops with an error.
 *
 * The app is an LSUIElement: this process and the game's supervisor have no
 * window, and the process that has one puts itself in the Dock. */
#import <AppKit/AppKit.h>

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static void tell(NSString *title, NSString *text, NSString *log)
{
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [NSApp activateIgnoringOtherApps:YES];
    NSAlert *alert = [NSAlert new];
    alert.messageText = title;
    alert.informativeText = text;
    [alert addButtonWithTitle:@"OK"];
    if (log)
        [alert addButtonWithTitle:@"Show Log"];
    if ([alert runModal] == NSAlertSecondButtonReturn)
        [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:@[[NSURL fileURLWithPath:log]]];
}

/* The game's own last words: its error lines start with a tag in brackets. */
static NSString *last_messages(NSString *log)
{
    NSData *data = [NSData dataWithContentsOfFile:log];
    if (data.length > 65536)
        data = [data subdataWithRange:NSMakeRange(data.length - 65536, 65536)];
    NSString *text = data ? [[NSString alloc] initWithData:data encoding:NSISOLatin1StringEncoding] : nil;
    NSMutableArray<NSString *> *found = [NSMutableArray new];
    for (NSString *line in [text componentsSeparatedByString:@"\n"])
        if ([line hasPrefix:@"[BW]"] || [line hasPrefix:@"[GPU-METAL]"])
            [found addObject:line.length > 300 ? [line substringToIndex:300] : line];
    if (found.count > 3)
        [found removeObjectsInRange:NSMakeRange(0, found.count - 3)];
    return [found componentsJoinedByString:@"\n"];
}

int main(void)
{
    @autoreleasepool {
        NSBundle *app = [NSBundle mainBundle];
        NSString *name = [app objectForInfoDictionaryKey:@"CFBundleName"] ?: @"Blood Wake";
        NSDictionary<NSString *, NSString *> *set = [app objectForInfoDictionaryKey:@"BWEnvironment"];
        NSString *run = [app objectForInfoDictionaryKey:@"BWRunFolder"];
        NSString *game = [app.executablePath.stringByDeletingLastPathComponent
                          stringByAppendingPathComponent:@"bloodwake"];
        NSFileManager *files = [NSFileManager defaultManager];

        for (NSString *key in set)
            setenv(key.UTF8String, set[key].UTF8String, 0);
        const char *disc = getenv("BW_GAME_DIR");
        if (!disc || ![files fileExistsAtPath:[@(disc) stringByAppendingPathComponent:@"default.xbe"]]) {
            tell([NSString stringWithFormat:@"%@ can't find the game's files.", name],
                 @"They may have been moved or deleted. Run Blood Wake Setup again to put them back.", nil);
            return 1;
        }
        if (!run || ![files createDirectoryAtPath:run withIntermediateDirectories:YES attributes:nil error:NULL]
            || chdir(run.fileSystemRepresentation) != 0) {
            tell([NSString stringWithFormat:@"%@ can't write its log.", name],
                 [NSString stringWithFormat:@"This folder could not be used:\n%@", run], nil);
            return 1;
        }

        NSString *log = [run stringByAppendingPathComponent:@"last-run.log"];
        rename("last-run.log", "previous-run.log");
        int fd = open("last-run.log", O_WRONLY | O_CREAT | O_TRUNC, 0600);
        posix_spawn_file_actions_t actions;
        char *argv[] = {(char *)game.fileSystemRepresentation, NULL};
        pid_t pid;
        int status = 0, rc = fd < 0 ? errno : posix_spawn_file_actions_init(&actions);
        if (!rc) {
            posix_spawn_file_actions_adddup2(&actions, fd, STDOUT_FILENO);
            posix_spawn_file_actions_adddup2(&actions, fd, STDERR_FILENO);
            rc = posix_spawn(&pid, argv[0], &actions, NULL, argv, environ);
            posix_spawn_file_actions_destroy(&actions);
            close(fd);
        }
        if (rc) {
            tell([NSString stringWithFormat:@"%@ couldn't start.", name], @(strerror(rc)), nil);
            return 1;
        }
        while (waitpid(pid, &status, 0) < 0)
            if (errno != EINTR)
                return 1;
        rc = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        /* Asked to quit, by Force Quit or by the Mac shutting down, is not a fault. */
        if (rc && rc != 128 + SIGTERM && rc != 128 + SIGKILL && rc != 128 + SIGINT)
            tell([NSString stringWithFormat:@"%@ stopped because of a problem.", name],
                 last_messages(log) ?: @"", log);
        return rc;
    }
}
