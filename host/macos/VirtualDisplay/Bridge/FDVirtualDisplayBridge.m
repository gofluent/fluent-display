#import "FDVirtualDisplayBridge.h"
#import <objc/runtime.h>

// Private CoreGraphics classes (macOS 13+). Declared here so ARC manages their
// ownership according to the alloc/init method families. The class symbols are
// resolved at launch from CoreGraphics via `-undefined dynamic_lookup`.
// This is the only file that depends on the CGVirtualDisplay private API.
@interface CGVirtualDisplayMode : NSObject
- (instancetype)initWithWidth:(unsigned int)width height:(unsigned int)height refreshRate:(double)refreshRate;
@end

@interface CGVirtualDisplaySettings : NSObject
@property (nonatomic, assign) unsigned int hiDPI;
@property (nonatomic, strong) NSArray *modes;
@property (nonatomic, assign) BOOL isReference;
@property (nonatomic, assign) double refreshDeadline;
@end

@interface CGVirtualDisplayDescriptor : NSObject
@property (nonatomic, strong) NSString *name;
@property (nonatomic, assign) unsigned int maxPixelsWide;
@property (nonatomic, assign) unsigned int maxPixelsHigh;
@property (nonatomic, assign) CGSize sizeInMillimeters;
@property (nonatomic, assign) unsigned int vendorID;
@property (nonatomic, assign) unsigned int productID;
@property (nonatomic, assign) unsigned int serialNum;
@property (nonatomic, assign) CGPoint redPrimary;
@property (nonatomic, assign) CGPoint greenPrimary;
@property (nonatomic, assign) CGPoint bluePrimary;
@property (nonatomic, assign) CGPoint whitePoint;
@property (nonatomic, strong) dispatch_queue_t queue;
@property (nonatomic, copy) void (^terminationHandler)(void);
@end

@interface CGVirtualDisplay : NSObject
@property (nonatomic, readonly) unsigned int displayID;
@property (nonatomic, readonly) NSString *name;
@property (nonatomic, readonly) unsigned int hiDPI;
- (instancetype)initWithDescriptor:(CGVirtualDisplayDescriptor *)descriptor;
- (BOOL)applySettings:(CGVirtualDisplaySettings *)settings;
@end

@implementation FDVirtualDisplayHandle {
    CGVirtualDisplay *_display;
    BOOL _applied;
    NSError *_lastError;
}

+ (BOOL)isSupported {
    static BOOL supported;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        supported = NSClassFromString(@"CGVirtualDisplay") != nil &&
                    NSClassFromString(@"CGVirtualDisplayDescriptor") != nil &&
                    NSClassFromString(@"CGVirtualDisplaySettings") != nil &&
                    NSClassFromString(@"CGVirtualDisplayMode") != nil;
    });
    return supported;
}

+ (NSString *)availabilityDescription {
    if (![self isSupported]) {
        return @"CGVirtualDisplay private API is not available in this CoreGraphics version";
    }
    return @"CGVirtualDisplay private API available (CoreGraphics runtime classes found)";
}

+ (NSUInteger)modeCountForDisplayID:(uint32_t)displayID {
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(displayID, NULL);
    if (!modes) return 0;
    NSUInteger count = (NSUInteger)CFArrayGetCount(modes);
    CFRelease(modes);
    return count;
}

+ (nullable NSDictionary<NSString *, NSNumber *> *)currentModeForDisplayID:(uint32_t)displayID {
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(displayID);
    if (!mode) return nil;
    NSDictionary *result = @{
        @"width": @(CGDisplayModeGetWidth(mode)),
        @"height": @(CGDisplayModeGetHeight(mode)),
        @"pixelWidth": @(CGDisplayModeGetPixelWidth(mode)),
        @"pixelHeight": @(CGDisplayModeGetPixelHeight(mode)),
        @"refreshRate": @(CGDisplayModeGetRefreshRate(mode)),
    };
    CFRelease(mode);
    return result;
}

- (nullable instancetype)initWithName:(NSString *)name
                        maxPixelsWide:(uint32_t)maxPixelsWide
                       maxPixelsHigh:(uint32_t)maxPixelsHigh
                    sizeInMillimeters:(CGSize)sizeInMillimeters
                             vendorID:(uint32_t)vendorID
                            productID:(uint32_t)productID
                            serialNum:(uint32_t)serialNum
                                queue:(dispatch_queue_t)queue
                   terminationHandler:(nullable FDVirtualDisplayTerminationHandler)handler {
    if (![FDVirtualDisplayHandle isSupported]) {
        return nil;
    }
    self = [super init];
    if (!self) return nil;

    CGVirtualDisplayDescriptor *descriptor = [[CGVirtualDisplayDescriptor alloc] init];
    descriptor.name = name;
    descriptor.maxPixelsWide = maxPixelsWide;
    descriptor.maxPixelsHigh = maxPixelsHigh;
    descriptor.vendorID = vendorID;
    descriptor.productID = productID;
    descriptor.serialNum = serialNum;
    descriptor.sizeInMillimeters = sizeInMillimeters;
    descriptor.redPrimary = CGPointMake(0.64, 0.33);
    descriptor.greenPrimary = CGPointMake(0.30, 0.60);
    descriptor.bluePrimary = CGPointMake(0.15, 0.06);
    descriptor.whitePoint = CGPointMake(0.3127, 0.3290);
    descriptor.queue = queue;
    if (handler) {
        dispatch_queue_t targetQueue = queue;
        FDVirtualDisplayTerminationHandler handlerCopy = [handler copy];
        descriptor.terminationHandler = ^{
            dispatch_async(targetQueue, ^{
                handlerCopy();
            });
        };
    }

    CGVirtualDisplay *display = [[CGVirtualDisplay alloc] initWithDescriptor:descriptor];
    if (!display) {
        _lastError = [NSError errorWithDomain:@"FluentDisplay.VirtualDisplay"
                                         code:3
                                     userInfo:@{NSLocalizedDescriptionKey: @"CGVirtualDisplay -initWithDescriptor: returned nil"}];
        return nil;
    }

    _display = display;
    _applied = NO;
    return self;
}

- (uint32_t)displayID {
    return _display ? _display.displayID : 0;
}

- (BOOL)applied {
    return _applied;
}

- (NSError *)lastError {
    return _lastError;
}

- (BOOL)applySettingsWithHiDPI:(uint32_t)hiDPI
                         modes:(const FDVirtualDisplayModeSpec *_Nullable)modes
                         count:(NSUInteger)count {
    if (!_display) {
        _lastError = [NSError errorWithDomain:@"FluentDisplay.VirtualDisplay"
                                         code:4
                                     userInfo:@{NSLocalizedDescriptionKey: @"Virtual display was not created"}];
        return NO;
    }
    CGVirtualDisplaySettings *settings = [[CGVirtualDisplaySettings alloc] init];
    settings.hiDPI = hiDPI;

    NSMutableArray *modeObjects = [NSMutableArray arrayWithCapacity:count];
    for (NSUInteger i = 0; i < count; i++) {
        FDVirtualDisplayModeSpec spec = modes[i];
        CGVirtualDisplayMode *mode = [[CGVirtualDisplayMode alloc] initWithWidth:spec.width
                                                                          height:spec.height
                                                                     refreshRate:spec.refreshRate];
        if (mode) {
            [modeObjects addObject:mode];
        }
    }
    settings.modes = modeObjects;

    BOOL ok = [_display applySettings:settings];
    if (!ok) {
        _lastError = [NSError errorWithDomain:@"FluentDisplay.VirtualDisplay"
                                         code:6
                                     userInfo:@{NSLocalizedDescriptionKey: @"CGVirtualDisplay applySettings: returned NO"}];
        return NO;
    }
    _applied = YES;
    return YES;
}

- (void)invalidate {
    _display = nil;
    _applied = NO;
}

@end
