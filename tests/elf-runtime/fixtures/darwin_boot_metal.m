#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            fprintf(stderr, "Missing default Metal device in guest\n");
            return 1;
        }
        NSString *driver = NSStringFromClass([device class]);
        printf("Metal device %s (%s)\n", device.name.UTF8String, driver.UTF8String);
        return [driver isEqualToString:@"VMIAMetalDevice"] ? 0 : 1;
    }
}
