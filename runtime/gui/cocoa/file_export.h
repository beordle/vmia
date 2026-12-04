#ifndef VMIA_COCOA_FILE_EXPORT_H
#define VMIA_COCOA_FILE_EXPORT_H

#import <Cocoa/Cocoa.h>
#import "../display_hal.h"

NS_ASSUME_NONNULL_BEGIN

typedef void (^VmiaFileExportReport)(HostFileExportStatus status);

@interface VmiaFileExport : NSObject <NSDraggingSource, NSFilePromiseProviderDelegate>
- (nullable instancetype)initWithURIList:(NSString *)uris controlSocket:(NSString *)control
                                   report:(VmiaFileExportReport)report;
- (void)prepareWithCompletion:(void (^)(BOOL ready))completion;
- (void)beginInView:(NSView *)view event:(NSEvent *)event;
- (void)cancel;
- (void)invalidate;
- (void)waitForWrites;
@end

NS_ASSUME_NONNULL_END
#endif
