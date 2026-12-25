/*
 * virtual_display_bridge.m — Objective-C ARC wrapper for private CGVirtualDisplay APIs.
 *
 * Uses NSClassFromString() for instantiation so linking succeeds cleanly against
 * the public CoreGraphics.framework stub on every macOS SDK while keeping full
 * ARC and selector type safety via @interface declarations.
 */

#import "virtual_display_bridge.h"

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <dispatch/dispatch.h>
#import <stdlib.h>

/* Private CoreGraphics classes present at runtime in CoreGraphics.framework. */
@interface CGVirtualDisplayMode : NSObject
- (instancetype)initWithWidth:(unsigned int)width
                       height:(unsigned int)height
                  refreshRate:(double)refreshRate;
@end

@interface CGVirtualDisplaySettings : NSObject
@property (nonatomic, strong) NSArray<CGVirtualDisplayMode *> *modes;
@property (nonatomic, assign) unsigned int hiDPI;
@end

@interface CGVirtualDisplayDescriptor : NSObject
@property (nonatomic, strong) dispatch_queue_t queue;
@property (nonatomic, strong) NSString *name;
@property (nonatomic, assign) unsigned int maxPixelsWide;
@property (nonatomic, assign) unsigned int maxPixelsHigh;
@property (nonatomic, assign) CGSize sizeInMillimeters;
@property (nonatomic, assign) unsigned int productID;
@property (nonatomic, assign) unsigned int vendorID;
@property (nonatomic, assign) unsigned int serialNum;
@property (nonatomic, assign) CGPoint redPrimary;
@property (nonatomic, assign) CGPoint greenPrimary;
@property (nonatomic, assign) CGPoint bluePrimary;
@property (nonatomic, assign) CGPoint whitePoint;
@end

@interface CGVirtualDisplay : NSObject
@property (nonatomic, readonly) CGDirectDisplayID displayID;
- (instancetype)initWithDescriptor:(CGVirtualDisplayDescriptor *)descriptor;
- (BOOL)applySettings:(CGVirtualDisplaySettings *)settings;
@end

struct dl165_vdisplay {
    CGVirtualDisplay *display;
    dispatch_queue_t  queue;
};

dl165_vdisplay_t *dl165_vdisplay_create(uint32_t width,
                                        uint32_t height,
                                        double refresh_hz,
                                        double width_mm,
                                        double height_mm,
                                        uint32_t vendor_id,
                                        uint32_t product_id,
                                        uint32_t serial,
                                        const char *name)
{
    @autoreleasepool {
        if (width == 0U || height == 0U || refresh_hz <= 0.0) {
            return NULL;
        }

        Class descCls     = NSClassFromString(@"CGVirtualDisplayDescriptor");
        Class modeCls     = NSClassFromString(@"CGVirtualDisplayMode");
        Class settingsCls = NSClassFromString(@"CGVirtualDisplaySettings");
        Class displayCls  = NSClassFromString(@"CGVirtualDisplay");
        if (!descCls || !modeCls || !settingsCls || !displayCls) {
            return NULL;
        }

        dispatch_queue_t queue = dispatch_queue_create("com.usbdisplay.dl165host.vdisplay",
                                                       DISPATCH_QUEUE_SERIAL);
        CGVirtualDisplayDescriptor *desc = [[descCls alloc] init];
        desc.queue = queue;
        desc.name = name && name[0] != '\0'
            ? [NSString stringWithUTF8String:name]
            : @"DL165-Display";
        desc.maxPixelsWide = (unsigned int)width;
        desc.maxPixelsHigh = (unsigned int)height;
        desc.sizeInMillimeters = CGSizeMake(width_mm > 0.0 ? width_mm : 217.0,
                                            height_mm > 0.0 ? height_mm : 136.0);
        desc.vendorID  = (unsigned int)vendor_id;
        desc.productID = (unsigned int)product_id;
        desc.serialNum = (unsigned int)serial;

        /* Standard sRGB chromaticity coordinates. */
        desc.redPrimary   = CGPointMake(0.64, 0.33);
        desc.greenPrimary = CGPointMake(0.30, 0.60);
        desc.bluePrimary  = CGPointMake(0.15, 0.06);
        desc.whitePoint   = CGPointMake(0.3127, 0.3290);

        CGVirtualDisplay *display = [[displayCls alloc] initWithDescriptor:desc];
        if (!display || display.displayID == kCGNullDirectDisplay) {
            return NULL;
        }

        CGVirtualDisplayMode *mode = [[modeCls alloc] initWithWidth:(unsigned int)width
                                                             height:(unsigned int)height
                                                        refreshRate:refresh_hz];
        CGVirtualDisplaySettings *settings = [[settingsCls alloc] init];
        settings.hiDPI = 0U;
        settings.modes = @[ mode ];

        if (![display applySettings:settings]) {
            return NULL;
        }

        dl165_vdisplay_t *vd = (dl165_vdisplay_t *)calloc(1U, sizeof(*vd));
        if (!vd) {
            return NULL;
        }
        vd->display = display;
        vd->queue   = queue;
        return vd;
    }
}

uint32_t dl165_vdisplay_get_id(const dl165_vdisplay_t *vd)
{
    if (!vd || !vd->display) {
        return 0U;
    }
    return (uint32_t)vd->display.displayID;
}

void dl165_vdisplay_destroy(dl165_vdisplay_t *vd)
{
    if (!vd) {
        return;
    }
    @autoreleasepool {
        vd->display = nil;
        vd->queue   = nil;
    }
    free(vd);
}
