/* Build with: clang -fobjc-arc -framework Cocoa tests/gui/cocoa_file_drop.m runtime/legacy/gui/cocoa/file_{drop.m,copy.c} -o /tmp/cocoa-file-drop */
#import "../../runtime/legacy/gui/cocoa/file_drop.h"
#import "../../runtime/legacy/gui/cocoa/file_copy.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

static NSURL *fixture_file(NSString *directory, NSString *name, NSString *contents) {
    assert([NSFileManager.defaultManager createDirectoryAtPath:directory withIntermediateDirectories:YES
                                                    attributes:nil error:NULL]);
    NSURL *url = [NSURL fileURLWithPath:[directory stringByAppendingPathComponent:name]];
    assert([contents writeToURL:url atomically:NO encoding:NSUTF8StringEncoding error:NULL]);
    return url;
}

static VmiaFileDrop *make_drop(NSPasteboard *pasteboard, NSArray<NSURL *> *urls) {
    [pasteboard clearContents];
    assert([pasteboard writeObjects:urls]);
    return [[VmiaFileDrop alloc] initWithPasteboard:pasteboard];
}

static NSArray<NSString *> *host_paths(NSString *root, VmiaFileDrop *drop) {
    NSMutableArray<NSString *> *paths = [NSMutableArray array];
    for (NSString *uri in [drop.uriList componentsSeparatedByString:@"\r\n"]) {
        if (!uri.length) continue;
        NSURL *url = [NSURL URLWithString:uri];
        assert(url.isFileURL && [url.path hasPrefix:@"/run/vmia-drops/"]);
        [paths addObject:[root stringByAppendingString:url.path]];
    }
    return paths;
}

static int cancel_after_progress(void *state) {
    unsigned int *checks = state;
    return ++*checks == 2;
}

int main(void) {
    @autoreleasepool {
        NSString *root = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
        NSFileManager *manager = NSFileManager.defaultManager;
        assert([manager createDirectoryAtPath:[root stringByAppendingPathComponent:@"run"]
                 withIntermediateDirectories:YES attributes:nil error:NULL]);
        int directory = vmia_file_drop_open_directory(root.fileSystemRepresentation);
        assert(directory >= 0);
        NSURL *first = fixture_file([root stringByAppendingPathComponent:@"external-one"], @"同名 #%.txt", @"one");
        NSURL *second = fixture_file([root stringByAppendingPathComponent:@"external-two"], @"同名 #%.txt", @"two");
        NSPasteboard *pasteboard = [NSPasteboard pasteboardWithUniqueName];
        VmiaFileDrop *drop = make_drop(pasteboard, @[first, second]);
        assert(drop && [drop.uriList containsString:@"%23%25.txt"] && ![drop.uriList containsString:root]);
        NSArray<NSString *> *paths = host_paths(root, drop);
        assert(paths.count == 2 && ![paths[0] isEqualToString:paths[1]]);
        assert([paths[0].lastPathComponent isEqualToString:paths[1].lastPathComponent]);
        assert(![manager fileExistsAtPath:paths[0]] && ![manager fileExistsAtPath:paths[1]]);
        assert([drop copyIntoDirectory:directory]);
        assert([[NSString stringWithContentsOfFile:paths[0] encoding:NSUTF8StringEncoding error:NULL] isEqualToString:@"one"]);
        assert([[NSString stringWithContentsOfFile:paths[1] encoding:NSUTF8StringEncoding error:NULL] isEqualToString:@"two"]);
        assert([manager fileExistsAtPath:first.path] && [manager fileExistsAtPath:second.path]);

        NSString *link = [root stringByAppendingPathComponent:@"link.txt"];
        assert(symlink(first.fileSystemRepresentation, link.fileSystemRepresentation) == 0);
        assert(!make_drop(pasteboard, @[[NSURL fileURLWithPath:link]]));

        VmiaFileDrop *interrupted = make_drop(pasteboard, @[first, second]);
        assert(interrupted);
        NSArray<NSString *> *interrupted_paths = host_paths(root, interrupted);
        assert([manager removeItemAtURL:second error:NULL]);
        assert(![interrupted copyIntoDirectory:directory]);
        assert(![manager fileExistsAtPath:interrupted_paths[0]]);

        NSString *tree = [root stringByAppendingPathComponent:@"文件夹 #1"];
        NSString *nested = [tree stringByAppendingPathComponent:@"sub/deep"];
        fixture_file(nested, @"hello %.txt", @"nested contents\n");
        assert([manager createDirectoryAtPath:[tree stringByAppendingPathComponent:@"empty"]
                 withIntermediateDirectories:YES attributes:nil error:NULL]);
        NSURL *folder = [NSURL fileURLWithPath:tree isDirectory:YES];
        VmiaFileDrop *directory_drop = make_drop(pasteboard, @[folder, first]);
        assert(directory_drop && [directory_drop.uriList containsString:@"%231/\r\n"]);
        paths = host_paths(root, directory_drop);
        assert(paths.count == 2 && [directory_drop copyIntoDirectory:directory]);
        NSString *nested_copy = [paths[0] stringByAppendingPathComponent:@"sub/deep/hello %.txt"];
        assert([[NSString stringWithContentsOfFile:nested_copy encoding:NSUTF8StringEncoding error:NULL]
                isEqualToString:@"nested contents\n"]);
        NSArray *empty = [manager contentsOfDirectoryAtPath:[paths[0] stringByAppendingPathComponent:@"empty"] error:NULL];
        assert(empty && !empty.count);

        int tree_fd = open(tree.fileSystemRepresentation, O_RDONLY | O_DIRECTORY);
        assert(tree_fd >= 0);
        assert(vmia_copy_drop_item(tree_fd, tree_fd, "recursive") == EINVAL);
        assert(![manager fileExistsAtPath:[tree stringByAppendingPathComponent:@"recursive"]]);
        assert(vmia_copy_drop_item(tree_fd, directory, "exported") == 0);
        NSString *exported = [root stringByAppendingPathComponent:@"run/vmia-drops/exported"];
        NSURL *marker = fixture_file(exported, @"existing.txt", @"keep destination");
        assert(vmia_copy_drop_item(tree_fd, directory, "exported") == EEXIST);
        assert([[NSString stringWithContentsOfURL:marker encoding:NSUTF8StringEncoding error:NULL]
                isEqualToString:@"keep destination"]);
        close(tree_fd);

        NSString *large = [root stringByAppendingPathComponent:@"large.bin"];
        NSMutableData *payload = [NSMutableData dataWithLength:24 * 1024 * 1024];
        memset(payload.mutableBytes, 0x9b, payload.length);
        assert([payload writeToFile:large atomically:NO]);
        int large_fd = open(large.fileSystemRepresentation, O_RDONLY);
        assert(large_fd >= 0);
        unsigned int checks = 0;
        assert(vmia_copy_drop_item_cancellable(large_fd, directory, "interrupted.bin",
                                               cancel_after_progress, &checks) == ECANCELED);
        assert(checks == 2 && faccessat(directory, "interrupted.bin", F_OK, 0) != 0);
        assert(lseek(large_fd, 0, SEEK_CUR) > 0);
        close(large_fd);
        assert([[NSData dataWithContentsOfFile:large] isEqualToData:payload]);

        VmiaFileDrop *paste = make_drop(pasteboard, @[folder, first]);
        assert(paste);
        NSArray<NSString *> *paste_paths = host_paths(root, paste);
        int selection[2];
        assert(pipe(selection) == 0);
        close(selection[0]);
        [paste writeClipboardTo:selection[1] directory:directory copiedFiles:YES];
        close(selection[1]);
        assert(![manager fileExistsAtPath:paste_paths[0]]);
        assert(pipe(selection) == 0);
        [paste writeClipboardTo:selection[1] directory:directory copiedFiles:YES];
        close(selection[1]);
        char listing[4096];
        ssize_t length = read(selection[0], listing, sizeof(listing));
        close(selection[0]);
        assert(length > 0);
        NSString *text = [[NSString alloc] initWithBytes:listing length:(size_t)length encoding:NSUTF8StringEncoding];
        assert([text hasPrefix:@"copy\nfile:///run/vmia-drops/"] && ![text hasSuffix:@"\n"]);
        assert([manager fileExistsAtPath:paste_paths[0]] && [manager fileExistsAtPath:paste_paths[1]]);
        assert(pipe(selection) == 0);
        [paste writeClipboardTo:selection[1] directory:directory copiedFiles:NO];
        close(selection[1]);
        length = read(selection[0], listing, sizeof(listing));
        close(selection[0]);
        assert(length == (ssize_t)paste.uriList.length);
        assert(!memcmp(listing, paste.uriList.UTF8String, (size_t)length));

        NSString *dir_link = [root stringByAppendingPathComponent:@"dir-link"];
        assert(symlink(tree.fileSystemRepresentation, dir_link.fileSystemRepresentation) == 0);
        assert(!make_drop(pasteboard, @[[NSURL fileURLWithPath:dir_link isDirectory:YES]]));

        VmiaFileDrop *failed_tree = make_drop(pasteboard, @[first, folder]);
        assert(failed_tree);
        NSArray<NSString *> *failed_paths = host_paths(root, failed_tree);
        NSString *nested_link = [nested stringByAppendingPathComponent:@"unsafe link"];
        assert(symlink(first.fileSystemRepresentation, nested_link.fileSystemRepresentation) == 0);
        assert(![failed_tree copyIntoDirectory:directory]);
        NSString *failed_batch = failed_paths[1].stringByDeletingLastPathComponent.stringByDeletingLastPathComponent;
        assert(![manager fileExistsAtPath:failed_batch]);
        NSString *drop_path = [root stringByAppendingPathComponent:@"run/vmia-drops"];
        for (NSString *name in [manager contentsOfDirectoryAtPath:drop_path error:NULL])
            assert(![name hasPrefix:@".vmia-drop-"] && ![name hasPrefix:@".stage-"]);

        [pasteboard releaseGlobally];
        close(directory);
        assert([manager removeItemAtPath:root error:NULL]);
    }
    puts("Cocoa file transfers cover nested directories, collisions, interrupted copies, and lazy clipboard staging");
}
