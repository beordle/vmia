// Exercise the guest driver without a guest, GPU or IOKit connection.
// Replace the private base classes that own the handler lists. Keep the
// driver's actual command buffer, device methods and IOKit argument packing.
#define _MTLObjectWithLabel TestMetalObject
#define _MTLCommandBuffer TestMetalBuffer
#define _MTLCommandQueue TestMetalQueue
#define _MTLDevice TestMetalDevice
#define IOConnectCallScalarMethod test_scalar_call
#define IOServiceClose test_close
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#import "guest/darwin/VMIAMetal/VMIAMetal.m"
#pragma clang diagnostic pop

enum Reply { Success, NoConnection, SubmitError, NoScalar, ZeroFence, WaitError };
static enum Reply reply;
static unsigned submits, waits, presentations, schedules, completions;
static MTLCommandBufferHandler scheduled, completed;
static NSError *failure;

@implementation TestMetalObject
@end
@implementation TestMetalDevice
- (instancetype)init { return [super init]; }
@end
@implementation TestMetalQueue
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLCommandQueueDescriptor *)desc {
    (void)device; (void)desc;
    return [super init];
}
@end

@implementation TestMetalBuffer
- (instancetype)initWithQueue:(id<MTLCommandQueue>)queue retainedReferences:(BOOL)retain {
    (void)queue; (void)retain;
    return [super init];
}
- (NSError *)error { return failure; }
- (void)addScheduledHandler:(MTLCommandBufferHandler)block { scheduled = [block copy]; }
- (void)addCompletedHandler:(MTLCommandBufferHandler)block { completed = [block copy]; }
- (void)didScheduleWithStartTime:(unsigned long long)start endTime:(unsigned long long)end error:(NSError *)error {
    (void)start; (void)end;
    ++schedules;
    failure = error;
    scheduled((id)self);
    scheduled = nil;
}
- (void)didCompleteWithStartTime:(unsigned long long)start endTime:(unsigned long long)end error:(NSError *)error {
    (void)start; (void)end;
    ++completions;
    assert(schedules == 1 && failure == error);
    completed((id)self);
    completed = nil;
}
@end

kern_return_t test_close(io_connect_t port) {
    assert(port == 123);
    return KERN_SUCCESS;
}

kern_return_t test_scalar_call(mach_port_t port, uint32_t op, const uint64_t *in, uint32_t count,
                               uint64_t *out, uint32_t *capacity) {
    assert(port == 123);
    if (op == VMIA_GPU_OP_SUBMIT) {
        assert(count == 2 && *capacity == 1);
        ++submits;
        *out = reply == ZeroFence ? 0 : 42;
        *capacity = reply == NoScalar ? 0 : 1;
        return reply == SubmitError ? KERN_INVALID_ARGUMENT : KERN_SUCCESS;
    }
    assert(op == VMIA_GPU_OP_WAIT_FENCE && count == 1 && in[0] == 42);
    ++waits;
    return reply == WaitError ? KERN_OPERATION_TIMED_OUT : KERN_SUCCESS;
}

@interface TestPresentation : NSObject
@property(nonatomic) BOOL inOrder;
@property(nonatomic, weak) id<MTLCommandBuffer> buffer;
@end
@implementation TestPresentation
- (void)present {
    self.inOrder = self.buffer.status == MTLCommandBufferStatusScheduled && waits == 1 && !completions;
    ++presentations;
}
@end

static int check(VMIAMetalCommandQueue *queue, enum Reply mode) {
    static const char *names[] = {"success", "no connection", "submit error", "missing scalar",
                                  "zero fence", "wait error"};
    static const kern_return_t causes[] = {KERN_SUCCESS, KERN_INVALID_CAPABILITY, KERN_INVALID_ARGUMENT,
                                           KERN_FAILURE, KERN_FAILURE, KERN_OPERATION_TIMED_OUT};
    reply = mode;
    failure = nil;
    submits = waits = presentations = schedules = completions = 0;
    queue->_vmiaDevice->_connect = mode == NoConnection ? MACH_PORT_NULL : 123;
    id<MTLCommandBuffer> buffer = [queue commandBuffer];
    TestPresentation *drawable = [TestPresentation new];
    drawable.buffer = buffer;
    [buffer presentDrawable:(id<MTLDrawable>)drawable];
    __block BOOL callback = NO;
    [buffer addCompletedHandler:^(id<MTLCommandBuffer> cb) {
        if (mode == Success) callback = cb.status == MTLCommandBufferStatusCompleted && !cb.error;
        else {
            NSError *cause = cb.error.userInfo[NSUnderlyingErrorKey];
            callback = cb.status == MTLCommandBufferStatusError &&
                       [cb.error.domain isEqualToString:MTLCommandBufferErrorDomain] &&
                       [cause.domain isEqualToString:NSMachErrorDomain] && cause.code == causes[mode];
        }
    }];
    assert(!presentations);
    [buffer commit];
    [buffer waitUntilScheduled];
    [buffer waitUntilCompleted];
    BOOL ok = callback && schedules == 1 && completions == 1 && presentations == (mode == Success)
              && (mode != Success || drawable.inOrder)
              && submits == (mode != NoConnection) && waits == (mode == Success || mode == WaitError);
    fprintf(stderr, "Metal %s: submits=%u waits=%u presents=%u status=%lu %s\n",
            names[mode], submits, waits, presentations, (unsigned long)buffer.status, ok ? "PASS" : "FAIL");
    return !ok;
}

int main(void) {
    @autoreleasepool {
        VMIAMetalCommandQueue *queue = [VMIAMetalCommandQueue new];
        queue->_vmiaDevice = [VMIAMetalDevice new];
        int failed = 0;
        for (enum Reply mode = Success; mode <= WaitError; ++mode) failed += check(queue, mode);
        failed += check(queue, Success);
        return failed;
    }
}
