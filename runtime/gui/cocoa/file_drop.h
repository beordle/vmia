#ifndef VMIA_COCOA_FILE_DROP_H
#define VMIA_COCOA_FILE_DROP_H

#import <Cocoa/Cocoa.h>

NS_ASSUME_NONNULL_BEGIN

int vmia_file_drop_open_directory(const char *guest_root);
int vmia_file_drop_open_home(const char *guest_home);

@interface VmiaFileDrop : NSObject
@property(nonatomic, readonly) NSString *uriList;
- (nullable instancetype)initWithPasteboard:(NSPasteboard *)pasteboard;
- (BOOL)copyIntoDirectory:(int)directory;
- (void)writeClipboardTo:(int)fd directory:(int)directory copiedFiles:(BOOL)copiedFiles;
@end

NS_ASSUME_NONNULL_END

#endif
