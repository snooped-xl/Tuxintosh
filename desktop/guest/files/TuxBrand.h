// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#import <AppKit/AppKit.h>
// Keep the supplied JPEG intact. Clip its presentation to the standard icon tile.
static NSImage *TuxintoshIcon(void) {
    static NSImage *tile;
    static dispatch_once_t once;
    dispatch_once(&once,^{
        NSString *path=[NSBundle.mainBundle pathForResource:@"Tuxintosh" ofType:@"jpg"];
        if(!path)path=@"/Applications/LinuxFiles.app/Contents/Resources/Tuxintosh.jpg";
        NSImage *original=[[NSImage alloc] initWithContentsOfFile:path];
        if(!original.isValid)return;
        tile=[NSImage imageWithSize:NSMakeSize(64,64) flipped:NO drawingHandler:^BOOL(NSRect r){
            [NSGraphicsContext saveGraphicsState];
            [[NSBezierPath bezierPathWithRoundedRect:r xRadius:14 yRadius:14] addClip];
            NSGraphicsContext.currentContext.imageInterpolation=NSImageInterpolationHigh;
            [original drawInRect:r fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0];
            [NSGraphicsContext restoreGraphicsState];
            return YES;
        }];
    });
    return tile;
}
