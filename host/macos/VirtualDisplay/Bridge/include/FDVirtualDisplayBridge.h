#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>

NS_ASSUME_NONNULL_BEGIN

/// C struct describing one virtual display mode. Layout is shared with Swift.
typedef struct {
    uint32_t width;
    uint32_t height;
    double refreshRate;
    uint32_t transferFunction;
} FDVirtualDisplayModeSpec;

typedef void (^FDVirtualDisplayTerminationHandler)(void);

/// Isolated bridge to the private CoreGraphics CGVirtualDisplay API.
///
/// The classes are resolved at runtime with NSClassFromString/objc_msgSend so
/// that the binary does not link against private symbols. This is the ONLY file
/// in the project that touches these classes.
@interface FDVirtualDisplayHandle : NSObject

/// YES when CGVirtualDisplay, CGVirtualDisplayDescriptor, CGVirtualDisplaySettings
/// and CGVirtualDisplayMode all exist in the running CoreGraphics.
+ (BOOL)isSupported;

/// Human readable description of the API availability (for logs / UI).
+ (NSString *)availabilityDescription;

/// Returns the number of modes CoreGraphics reports for a display, 0 on error.
+ (NSUInteger)modeCountForDisplayID:(uint32_t)displayID;

/// Returns an NSDictionary description of the current mode (width/height/pixel/refresh) or nil.
+ (nullable NSDictionary<NSString *, NSNumber *> *)currentModeForDisplayID:(uint32_t)displayID;

/// Creates the virtual display object. Returns nil when the private API is unavailable
/// or the display could not be created.
- (nullable instancetype)initWithName:(NSString *)name
                        maxPixelsWide:(uint32_t)maxPixelsWide
                       maxPixelsHigh:(uint32_t)maxPixelsHigh
                    sizeInMillimeters:(CGSize)sizeInMillimeters
                             vendorID:(uint32_t)vendorID
                            productID:(uint32_t)productID
                            serialNum:(uint32_t)serialNum
                                queue:(dispatch_queue_t)queue
                   terminationHandler:(nullable FDVirtualDisplayTerminationHandler)handler;

@property (nonatomic, readonly) uint32_t displayID;
@property (nonatomic, readonly) BOOL applied;
@property (nonatomic, readonly) NSError *_Nullable lastError;

/// Applies the mode list and HiDPI flag. YES on success.
- (BOOL)applySettingsWithHiDPI:(uint32_t)hiDPI
                         modes:(const FDVirtualDisplayModeSpec *_Nullable)modes
                         count:(NSUInteger)count;

/// Releases the display; macOS removes it immediately.
- (void)invalidate;

@end

NS_ASSUME_NONNULL_END
