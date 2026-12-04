#import "file_drop.h"
#import "file_copy.h"
#import "../display_hal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const char drop_directory[] = "vmia-drops";
static NSString *const guest_drop_path = @"/run/vmia-drops";
static const int drop_open_flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

static int open_staging_directory(int parent, const char *name) {
    int directory = -1;
    if (mkdirat(parent, name, 0700) == 0 || errno == EEXIST)
        directory = openat(parent, name, drop_open_flags);
    int error = errno;
    close(parent);
    if (directory < 0) errno = error;
    return directory;
}

int vmia_file_drop_open_directory(const char *guest_root) {
    int root = open(guest_root, drop_open_flags);
    if (root < 0) return -1;
    int run = openat(root, "run", drop_open_flags);
    close(root);
    if (run < 0) return -1;
    return open_staging_directory(run, drop_directory);
}

int vmia_file_drop_open_home(const char *guest_home) {
    int root = open(guest_home, drop_open_flags);
    if (root < 0) return -1;
    // The bundled rootfs maps /run/vmia-drops to this writable directory.
    return open_staging_directory(root, ".vmia-drops");
}

@implementation VmiaFileDrop {
    NSArray<NSURL *> *_files;
    NSIndexSet *_directories;
    NSString *_batch;
    BOOL _staged;
}

static NSString *item_directory(NSUInteger index) {
    return [NSString stringWithFormat:@"%lu", (unsigned long)(index + 1)];
}

static NSString *source_path(NSURL *url) {
    // A directory URL may end in '/', which would make lstat follow a link.
    NSString *path = url.path;
    while (path.length > 1 && [path hasSuffix:@"/"]) path = [path substringToIndex:path.length - 1];
    return path;
}

- (nullable instancetype)initWithPasteboard:(NSPasteboard *)pasteboard {
    self = [super init];
    if (!self) return nil;
    NSArray<NSURL *> *urls = [pasteboard readObjectsForClasses:@[NSURL.class]
        options:@{NSPasteboardURLReadingFileURLsOnlyKey: @YES}];
    if (!urls.count) return nil;

    _batch = NSUUID.UUID.UUIDString;
    NSMutableIndexSet *directories = [NSMutableIndexSet indexSet];
    NSMutableString *uris = [NSMutableString string];
    for (NSUInteger i = 0; i < urls.count; ++i) {
        NSURL *url = urls[i];
        NSString *name = url.lastPathComponent;
        struct stat info;
        NSString *source = source_path(url);
        const char *path = source.fileSystemRepresentation;
        if (!url.isFileURL || (url.host.length && [url.host caseInsensitiveCompare:@"localhost"] != NSOrderedSame) ||
            !name.length || [name isEqualToString:@"/"] || [name isEqualToString:@"."] || [name isEqualToString:@".."] ||
            !path || lstat(path, &info) != 0 || (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode))) return nil;
        NSString *guest = [guest_drop_path stringByAppendingPathComponent:_batch];
        guest = [[guest stringByAppendingPathComponent:item_directory(i)] stringByAppendingPathComponent:name];
        BOOL directory = S_ISDIR(info.st_mode);
        if (directory) [directories addIndex:i];
        NSString *uri = [NSURL fileURLWithPath:guest isDirectory:directory].absoluteString;
        if (uri.length + 2 > HOST_FILE_URI_LIST_MAX_BYTES - uris.length) return nil;
        [uris appendFormat:@"%@\r\n", uri];
    }
    _files = [urls copy];
    _directories = [directories copy];
    _uriList = [uris copy];
    return self;
}

static int closed_reader(void *context) {
    struct pollfd pipe = {.fd = *(const int *)context, .events = POLLOUT};
    int result = poll(&pipe, 1, 0);
    return (result < 0 && errno != EINTR) || (result > 0 && (pipe.revents & (POLLERR | POLLHUP | POLLNVAL)));
}

static BOOL copy_item(NSURL *file, int directory, BOOL expect_directory, int *reader) {
    NSString *path = source_path(file);
    int source = open(path.fileSystemRepresentation, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (source < 0) return NO;
    struct stat info;
    BOOL copied = fstat(source, &info) == 0 && (BOOL)S_ISDIR(info.st_mode) == expect_directory &&
        !vmia_copy_drop_item_cancellable(source, directory, file.lastPathComponent.fileSystemRepresentation,
                                         reader ? closed_reader : NULL, reader);
    close(source);
    return copied;
}

- (BOOL)stageIntoDirectory:(int)directory reader:(int *)reader {
    if (_staged) return YES;
    NSString *temporary = [@".stage-" stringByAppendingString:_batch];
    const char *staging = temporary.fileSystemRepresentation;
    const int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    if (reader && closed_reader(reader)) return NO;
    if (mkdirat(directory, staging, 0700) != 0) return NO;
    int batch_fd = openat(directory, staging, flags);
    if (batch_fd < 0) {
        unlinkat(directory, staging, AT_REMOVEDIR);
        return NO;
    }

    NSUInteger count = 0;
    for (; count < _files.count; ++count) {
        const char *slot = item_directory(count).fileSystemRepresentation;
        if (mkdirat(batch_fd, slot, 0700) != 0) break;
        int fd = openat(batch_fd, slot, flags);
        BOOL copied = fd >= 0 && copy_item(_files[count], fd, [_directories containsIndex:count], reader);
        if (fd >= 0) close(fd);
        if (!copied) break;
    }
    close(batch_fd);
    if (count == _files.count && (!reader || !closed_reader(reader)) &&
        renameatx_np(directory, staging, directory, _batch.fileSystemRepresentation, RENAME_EXCL) == 0) {
        _staged = YES;
    } else {
        vmia_remove_drop_item(directory, staging);
    }
    return _staged;
}

- (BOOL)copyIntoDirectory:(int)directory {
    return [self stageIntoDirectory:directory reader:NULL];
}

- (void)writeClipboardTo:(int)fd directory:(int)directory copiedFiles:(BOOL)copiedFiles {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 || fcntl(fd, F_SETNOSIGPIPE, 1) < 0 ||
        ![self stageIntoDirectory:directory reader:&fd]) return;

    NSString *text = _uriList;
    if (copiedFiles) {
        text = [@"copy\n" stringByAppendingString:[text stringByReplacingOccurrencesOfString:@"\r\n" withString:@"\n"]];
        text = [text substringToIndex:text.length - 1];
    }
    NSData *data = [text dataUsingEncoding:NSUTF8StringEncoding];
    struct pollfd pipe = {.fd = fd, .events = POLLOUT};
    size_t sent = 0;
    while (sent < data.length) {
        if (poll(&pipe, 1, 2500) <= 0 || pipe.revents != POLLOUT) return;
        ssize_t size = write(fd, (const char *)data.bytes + sent, data.length - sent);
        if (size > 0) sent += (size_t)size;
        else if (size == 0 || (errno != EAGAIN && errno != EINTR)) return;
    }
}
@end
