#import "file_export.h"
#import "file_copy.h"
#import "../../macos/instance_control.h"
#import "../../macos/rootfs.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

@implementation VmiaFileExport {
    NSString *_control;
    NSArray<NSString *> *_paths;
    NSIndexSet *_directories;
    NSOperationQueue *_work;
    NSMutableIndexSet *_completed;
    VmiaFileExportReport _report;
    BOOL _nativeEnded, _failed, _invalidated;
}

- (nullable instancetype)initWithURIList:(NSString *)uris controlSocket:(NSString *)control
                                   report:(VmiaFileExportReport)report {
    self = [super init];
    if (!self) return nil;
    NSMutableArray<NSString *> *paths = [NSMutableArray array];
    for (NSString *line in [uris componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet]) {
        if (!line.length || [line hasPrefix:@"#"]) continue;
        NSURLComponents *uri = [NSURLComponents componentsWithString:line];
        if (!uri.scheme || [uri.scheme caseInsensitiveCompare:@"file"] != NSOrderedSame ||
            (uri.host.length && [uri.host caseInsensitiveCompare:@"localhost"] != NSOrderedSame) ||
            uri.user || uri.password || uri.port || uri.query || uri.fragment) return nil;
        NSString *path = uri.percentEncodedPath.stringByRemovingPercentEncoding;
        while (path.length > 1 && [path hasSuffix:@"/"]) path = [path substringToIndex:path.length - 1];
        const char *utf8 = path.UTF8String;
        NSString *name = path.lastPathComponent;
        NSUInteger bytes = [path lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
        if (![path hasPrefix:@"/"] || path.length == 1 || !name.length || [name isEqualToString:@"."] ||
            [name isEqualToString:@".."] || !utf8 || bytes != strlen(utf8) || bytes >= ROOTFS_PATH_MAX ||
            paths.count == 256) return nil;
        [paths addObject:path];
    }
    if (!paths.count) return nil;
    _paths = [paths copy];
    _control = [control copy];
    _report = [report copy];
    _completed = [[NSMutableIndexSet alloc] init];
    _work = [[NSOperationQueue alloc] init];
    _work.name = @"vmia.file-export";
    _work.maxConcurrentOperationCount = 1;
    _work.qualityOfService = NSQualityOfServiceUserInitiated;
    return self;
}

- (BOOL)isInvalidated {
    @synchronized (self) { return _invalidated; }
}

- (void)prepareWithCompletion:(void (^)(BOOL ready))completion {
    [_work addOperationWithBlock:^{
        NSMutableIndexSet *directories = [NSMutableIndexSet indexSet];
        BOOL ready = YES;
        for (NSUInteger i = 0; i < self->_paths.count; ++i) {
            if ([self isInvalidated]) return;
            int fd = instance_open_export_item(self->_control.fileSystemRepresentation, self->_paths[i].UTF8String);
            if (fd < 0) { ready = NO; break; }
            struct stat info;
            ready = fstat(fd, &info) == 0;
            close(fd);
            if (!ready) break;
            if (S_ISDIR(info.st_mode)) [directories addIndex:i];
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!self->_report) return;
            self->_directories = [directories copy];
            completion(ready);
        });
    }];
}

- (void)beginInView:(NSView *)view event:(NSEvent *)event {
    NSMutableArray<NSDraggingItem *> *items = [NSMutableArray arrayWithCapacity:_paths.count];
    NSPoint pointer = [view convertPoint:event.locationInWindow fromView:nil];
    NSRect frame = NSMakeRect(pointer.x - 16, pointer.y - 16, 32, 32);
    for (NSUInteger i = 0; i < _paths.count; ++i) {
        BOOL directory = [_directories containsIndex:i];
        NSFilePromiseProvider *promise = [[NSFilePromiseProvider alloc]
            initWithFileType:directory ? @"public.folder" : @"public.data" delegate:self];
        promise.userInfo = @(i);
        NSDraggingItem *item = [[NSDraggingItem alloc] initWithPasteboardWriter:promise];
        NSImage *icon = [NSImage imageNamed:_paths.count > 1 ? NSImageNameMultipleDocuments :
                          directory ? NSImageNameFolder : NSImageNameActionTemplate];
        [item setDraggingFrame:frame contents:icon];
        [items addObject:item];
    }
    NSDraggingSession *session = [view beginDraggingSessionWithItems:items event:event source:self];
    session.draggingFormation = NSDraggingFormationStack;
}

- (void)invalidate {
    @synchronized (self) { _invalidated = YES; }
    _report = nil;
}

- (void)waitForWrites {
    [_work waitUntilAllOperationsAreFinished];
}

- (void)finish:(HostFileExportStatus)status {
    VmiaFileExportReport report = _report;
    [self invalidate];
    if (report) report(status);
}

- (void)cancel {
    [self finish:HOST_FILE_EXPORT_CANCELLED];
}

- (void)checkForMissingPromises {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (!self->_report || self->_completed.count == self->_paths.count) return;
        if (self->_work.operationCount) [self checkForMissingPromises];
        else [self finish:HOST_FILE_EXPORT_CANCELLED];
    });
}

- (void)completeIfReady {
    if (_nativeEnded && _completed.count == _paths.count)
        [self finish:_failed ? HOST_FILE_EXPORT_CANCELLED : HOST_FILE_EXPORT_FINISHED];
}

- (NSDragOperation)draggingSession:(NSDraggingSession *)session sourceOperationMaskForDraggingContext:(NSDraggingContext)context {
    (void)session;
    @synchronized (self) {
        return !_invalidated && context == NSDraggingContextOutsideApplication ? NSDragOperationCopy : NSDragOperationNone;
    }
}

- (void)draggingSession:(NSDraggingSession *)session willBeginAtPoint:(NSPoint)screenPoint {
    (void)session;
    (void)screenPoint;
    if (_report) _report(HOST_FILE_EXPORT_STARTED);
}

- (void)draggingSession:(NSDraggingSession *)session endedAtPoint:(NSPoint)screenPoint operation:(NSDragOperation)operation {
    (void)session;
    (void)screenPoint;
    if (!_report) return;
    if (operation != NSDragOperationCopy) {
        [self cancel];
        return;
    }
    _nativeEnded = YES;
    _report(HOST_FILE_EXPORT_DROPPED);
    [self completeIfReady];
    if (_report) [self checkForMissingPromises];
}

- (NSString *)filePromiseProvider:(NSFilePromiseProvider *)promise fileNameForType:(NSString *)type {
    (void)type;
    return _paths[[promise.userInfo unsignedIntegerValue]].lastPathComponent;
}

- (NSOperationQueue *)operationQueueForFilePromiseProvider:(NSFilePromiseProvider *)promise {
    (void)promise;
    return _work;
}

static int export_cancelled(void *context) {
    return [(__bridge VmiaFileExport *)context isInvalidated];
}

static int deliver_item(int source, NSURL *destination, VmiaFileExport *export) {
    if (!destination.isFileURL) return EINVAL;
    NSURL *folder = destination.URLByDeletingLastPathComponent;
    int parent = open(folder.fileSystemRepresentation, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (parent < 0) return errno;
    int error = vmia_copy_drop_item_cancellable(source, parent, destination.lastPathComponent.fileSystemRepresentation,
                                                 export_cancelled, (__bridge void *)export);
    close(parent);
    return error;
}

- (void)filePromiseProvider:(NSFilePromiseProvider *)promise writePromiseToURL:(NSURL *)url
          completionHandler:(void (^)(NSError *_Nullable error))completionHandler {
    NSUInteger index = [promise.userInfo unsignedIntegerValue];
    int error = [self isInvalidated] ? ECANCELED : 0;
    if (!error) {
        int source = instance_open_export_item(_control.fileSystemRepresentation, _paths[index].UTF8String);
        if (source < 0) error = errno;
        else {
            struct stat info;
            if (fstat(source, &info) != 0) error = errno;
            else if ((BOOL)S_ISDIR(info.st_mode) != [_directories containsIndex:index]) error = EINVAL;
            else error = deliver_item(source, url, self);
            close(source);
        }
    }
    completionHandler(error ? [NSError errorWithDomain:NSPOSIXErrorDomain code:error userInfo:nil] : nil);
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!self->_report) return;
        [self->_completed addIndex:index];
        self->_failed |= error != 0;
        [self completeIfReady];
    });
}
@end
