#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <time.h>

static volatile sig_atomic_t stopping = 0;

static void stopObserving(int signalNumber) {
    (void)signalNumber;
    stopping = 1;
}

int main(void) {
    @autoreleasepool {
        struct sigaction action = {0};
        action.sa_handler = stopObserving;
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGINT, &action, NULL) != 0 ||
            sigaction(SIGTERM, &action, NULL) != 0) {
            perror("sigaction");
            return 1;
        }

        while (!stopping) {
            @autoreleasepool {
                NSRunningApplication *application =
                    NSWorkspace.sharedWorkspace.frontmostApplication;
                NSDictionary *sample = @{
                    @"timestamp": @([NSDate timeIntervalSinceReferenceDate] +
                                     NSTimeIntervalSince1970),
                    @"pid": @(application ? application.processIdentifier : 0),
                    @"bundle_id": application.bundleIdentifier ?: (id)NSNull.null
                };
                NSError *error = nil;
                NSData *data = [NSJSONSerialization dataWithJSONObject:sample
                                                              options:0
                                                                error:&error];
                if (!data) {
                    fprintf(stderr, "JSON serialization failed: %s\n",
                            error.localizedDescription.UTF8String);
                    return 1;
                }
                if (fwrite(data.bytes, 1, data.length, stdout) != data.length ||
                    fputc('\n', stdout) == EOF || fflush(stdout) == EOF) {
                    perror("stdout");
                    return 1;
                }
            }

            struct timespec remaining = {.tv_sec = 1, .tv_nsec = 0};
            while (!stopping && nanosleep(&remaining, &remaining) != 0) {
                if (errno != EINTR) {
                    perror("nanosleep");
                    return 1;
                }
            }
        }
    }
    return 0;
}
