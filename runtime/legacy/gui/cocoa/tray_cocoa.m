#import <Cocoa/Cocoa.h>
#import "tray_cocoa.h"
#include "../../core/desktop_tray.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

@interface VmiaTrayPresentation : NSObject
@property NSStatusItem *status;
@property NSMenu *menu;
@property uint32_t identifier, revision, flags;
@end
@implementation VmiaTrayPresentation
@end

@interface VmiaCocoaTray : NSObject <NSMenuDelegate> {
    int _listener, _client;
    uint64_t _connection;
    dispatch_source_t _acceptSource, _readSource;
    NSMutableDictionary<NSNumber *, VmiaTrayPresentation *> *_presentations;
    VmiaTray _tray;
    VmiaTrayHeader _header;
    union { VmiaTrayItem item; uint32_t remove; } _data;
    size_t _received;
}
- (instancetype)initWithPath:(const char *)path;
- (void)stop;
@end

@implementation VmiaCocoaTray
- (instancetype)initWithPath:(const char *)path {
    if (!(self = [super init])) return nil;
    _listener = _client = -1;
    _presentations = [NSMutableDictionary new];
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (strlcpy(addr.sun_path, path, sizeof(addr.sun_path)) >= sizeof(addr.sun_path)) return nil;
    addr.sun_len = SUN_LEN(&addr);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return nil;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
        bind(fd, (struct sockaddr *)&addr, addr.sun_len) < 0 || listen(fd, 4) < 0) {
        close(fd);
        return nil;
    }
    _listener = fd;
    _acceptSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0, dispatch_get_main_queue());
    __weak VmiaCocoaTray *weakSelf = self;
    dispatch_source_set_event_handler(_acceptSource, ^{ [weakSelf acceptClient]; });
    dispatch_source_set_cancel_handler(_acceptSource, ^{ close(fd); });
    dispatch_resume(_acceptSource);
    return self;
}

- (void)acceptClient {
    int fd = accept(_listener, NULL, NULL);
    if (fd < 0) return;
    int one = 1;
    if (_client >= 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) < 0) {
        close(fd);
        return;
    }
    _client = fd;
    _received = 0;
    uint64_t connection = ++_connection;
    _readSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0, dispatch_get_main_queue());
    __weak VmiaCocoaTray *weakSelf = self;
    dispatch_source_set_event_handler(_readSource, ^{ [weakSelf receiveFrom:connection]; });
    dispatch_source_set_cancel_handler(_readSource, ^{ close(fd); });
    dispatch_resume(_readSource);
}

- (void)removePresentation:(NSNumber *)key {
    VmiaTrayPresentation *entry = _presentations[key];
    if (entry) {
        [NSStatusBar.systemStatusBar removeStatusItem:entry.status];
        [_presentations removeObjectForKey:key];
    }
}

- (void)disconnectClient {
    if (_client >= 0) {
        _client = -1;
        dispatch_source_cancel(_readSource);
        _readSource = nil;
    }
    for (NSNumber *key in _presentations.allKeys) [self removePresentation:key];
    _tray = (VmiaTray){0};
}

- (void)stop {
    if (_listener >= 0) {
        _listener = -1;
        dispatch_source_cancel(_acceptSource);
        _acceptSource = nil;
    }
    [self disconnectClient];
}

- (NSString *)labelFor:(const char *)label {
    return [NSString stringWithUTF8String:label] ?: @"";
}

- (NSImage *)imageFor:(const VmiaTrayItem *)item {
    if (!item->width) return [NSImage imageWithSystemSymbolName:@"circle.fill" accessibilityDescription:nil];
    NSInteger width = item->width, height = item->height;
    NSBitmapImageRep *bitmap = [[NSBitmapImageRep alloc]
        initWithBitmapDataPlanes:NULL pixelsWide:width pixelsHigh:height bitsPerSample:8 samplesPerPixel:4
        hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace
        bitmapFormat:NSBitmapFormatAlphaNonpremultiplied bytesPerRow:width * 4 bitsPerPixel:32];
    if (!bitmap) return nil;
    memcpy(bitmap.bitmapData, item->rgba, (size_t)(width * height * 4));
    CGFloat scale = 18.0 / MAX(width, height);
    NSSize size = NSMakeSize(width * scale, height * scale);
    bitmap.size = size;
    NSImage *image = [[NSImage alloc] initWithSize:size];
    [image addRepresentation:bitmap];
    return image;
}

- (void)present:(const VmiaTrayItem *)item {
    NSNumber *key = @(item->id);
    VmiaTrayPresentation *entry = _presentations[key];
    if (!entry) {
        entry = [VmiaTrayPresentation new];
        entry.status = [NSStatusBar.systemStatusBar statusItemWithLength:NSVariableStatusItemLength];
        entry.identifier = item->id;
        entry.status.button.target = self;
        entry.status.button.action = @selector(statusClick:);
        [entry.status.button sendActionOn:NSEventMaskLeftMouseUp | NSEventMaskRightMouseUp];
        _presentations[key] = entry;
    }
    NSString *title = [self labelFor:item->title];
    entry.status.button.image = [self imageFor:item];
    entry.status.button.toolTip = title;
    entry.status.button.accessibilityLabel = title;
    entry.flags = item->flags;
    entry.revision = item->revision;
    NSMenu *root = [[NSMenu alloc] initWithTitle:title];
    root.autoenablesItems = NO;
    root.delegate = self;
    NSMutableArray<NSMenu *> *submenus = [NSMutableArray arrayWithCapacity:item->menu_count];
    for (uint32_t i = 0; i < item->menu_count; ++i) {
        const VmiaTrayMenuRow *row = &item->menu[i];
        NSMenu *parent = row->parent < 0 ? root : submenus[(NSUInteger)row->parent];
        NSMenuItem *menuItem;
        NSMenu *submenu = root;
        if (row->flags & VMIA_TRAY_MENU_SEPARATOR) {
            menuItem = NSMenuItem.separatorItem;
        } else {
            menuItem = [[NSMenuItem alloc] initWithTitle:[self labelFor:row->label] action:@selector(menuClick:) keyEquivalent:@""];
            menuItem.target = self;
            menuItem.enabled = !(row->flags & VMIA_TRAY_MENU_DISABLED);
            menuItem.state = row->flags & VMIA_TRAY_MENU_CHECKED ? NSControlStateValueOn : NSControlStateValueOff;
            VmiaTrayAction action = {item->id, item->revision, row->id};
            menuItem.representedObject = [NSData dataWithBytes:&action length:sizeof(action)];
            if (row->flags & VMIA_TRAY_MENU_SUBMENU) {
                submenu = [[NSMenu alloc] initWithTitle:menuItem.title];
                submenu.autoenablesItems = NO;
                menuItem.submenu = submenu;
            }
        }
        [parent addItem:menuItem];
        [submenus addObject:submenu];
    }
    entry.menu = root;
}

- (void)receiveFrom:(uint64_t)connection {
    if (_client < 0 || connection != _connection) return;
    // Bound work per run-loop iteration when an application updates rapidly.
    for (unsigned i = 0; i < 32; ++i) {
        BOOL header = _received < sizeof(_header);
        size_t offset = header ? _received : _received - sizeof(_header);
        size_t length = header ? sizeof(_header) : _header.size;
        uint8_t *buffer = header ? (uint8_t *)&_header : (uint8_t *)&_data;
        ssize_t n = recv(_client, buffer + offset, length - offset, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n <= 0) { [self disconnectClient]; return; }
        _received += (size_t)n;
        if (header && _received == sizeof(_header) &&
            (_header.magic != VMIA_TRAY_MAGIC ||
             !((_header.opcode == VMIA_TRAY_UPDATE && _header.size == sizeof(_data.item)) ||
               (_header.opcode == VMIA_TRAY_REMOVE && _header.size == sizeof(_data.remove))))) {
            [self disconnectClient];
            return;
        }
        if (!header && _received == sizeof(_header) + _header.size) {
            if (_header.opcode == VMIA_TRAY_UPDATE) {
                if (vmia_tray_update(&_tray, &_data.item)) [self present:&_data.item];
            } else if (vmia_tray_remove(&_tray, _data.remove)) {
                [self removePresentation:@(_data.remove)];
            }
            _received = 0;
        }
    }
}

- (void)sendAction:(VmiaTrayOpcode)opcode action:(VmiaTrayAction)action {
    if (_client < 0 || !vmia_tray_action(&_tray, opcode, action)) return;
    struct { VmiaTrayHeader header; VmiaTrayAction action; } frame = {
        {VMIA_TRAY_MAGIC, opcode, sizeof(action)}, action};
    ssize_t n;
    do { n = send(_client, &frame, sizeof(frame), 0); } while (n < 0 && errno == EINTR);
    if (n != sizeof(frame)) [self disconnectClient];
}

- (void)statusClick:(NSStatusBarButton *)sender {
    for (VmiaTrayPresentation *entry in _presentations.allValues) {
        if (entry.status.button != sender) continue;
        BOOL right = NSApp.currentEvent.type == NSEventTypeRightMouseUp;
        if (right || entry.flags & VMIA_TRAY_MENU_ONLY) {
            if (entry.menu.numberOfItems)
                [entry.menu popUpMenuPositioningItem:nil atLocation:NSMakePoint(0, NSHeight(sender.bounds)) inView:sender];
        } else {
            [self sendAction:VMIA_TRAY_ACTIVATE action:(VmiaTrayAction){entry.identifier, entry.revision, 0}];
        }
        return;
    }
}

- (void)menuWillOpen:(NSMenu *)menu {
    for (VmiaTrayPresentation *entry in _presentations.allValues)
        if (entry.menu == menu)
            [self sendAction:VMIA_TRAY_MENU_OPEN action:(VmiaTrayAction){entry.identifier, entry.revision, 0}];
}

- (void)menuClick:(NSMenuItem *)sender {
    NSData *data = sender.representedObject;
    VmiaTrayAction action;
    if (data.length != sizeof(action)) return;
    [data getBytes:&action length:sizeof(action)];
    [self sendAction:VMIA_TRAY_MENU_CLICK action:action];
}
@end

void *cocoa_tray_start(const char *path) {
    return (__bridge_retained void *)[[VmiaCocoaTray alloc] initWithPath:path];
}

void cocoa_tray_stop(void *handle) {
    VmiaCocoaTray *tray = (__bridge_transfer VmiaCocoaTray *)handle;
    [tray stop];
}
