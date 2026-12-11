/*
 * MACDRV Cocoa status item class
 *
 * Copyright 2011, 2012, 2013 Ken Thomases for CodeWeavers Inc.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#import <Cocoa/Cocoa.h>
#include "macdrv_cocoa.h"
#import "cocoa_app.h"
#import "cocoa_event.h"

#pragma GCC diagnostic ignored "-Wdeclaration-after-statement"


@interface WineStatusItem : NSObject
{
    NSStatusItem* item;
    WineEventQueue* queue;
}

@property (retain, nonatomic) NSStatusItem* item;
@property (assign, nonatomic) WineEventQueue* queue;

@end


@implementation WineStatusItem

@synthesize item, queue;

    - (id) initWithEventQueue:(WineEventQueue*)inQueue
    {
        self = [super init];
        if (self)
        {
            NSStatusBar* statusBar = [NSStatusBar systemStatusBar];
            NSStatusBarButton* button;

            item = [[statusBar statusItemWithLength:NSSquareStatusItemLength] retain];
            queue = inQueue;

            button = item.button;
            if (button)
            {
                button.imageScaling = NSImageScaleProportionallyDown;
                button.target = self;
                button.action = @selector(handleButtonAction:);
                [button sendActionOn:NSEventMaskLeftMouseUp |
                                     NSEventMaskRightMouseUp |
                                     NSEventMaskOtherMouseUp];
            }
            item.visible = YES;
        }
        return self;
    }

    - (void) dealloc
    {
        if (item)
        {
            NSStatusBar* statusBar = [NSStatusBar systemStatusBar];
            NSStatusBarButton* button = item.button;
            if (button)
            {
                button.target = nil;
                button.action = NULL;
            }
            [statusBar removeStatusItem:item];
            [item release];
        }
        [super dealloc];
    }

    - (void) setImage:(NSImage*)inImage
    {
        NSStatusBarButton* button = item.button;
        if (button)
            button.image = inImage;
    }

    - (void) setToolTip:(NSString*)tip
    {
        NSStatusBarButton* button = item.button;
        if (button)
            button.toolTip = tip;
    }

    - (void) removeFromStatusBar
    {
        if (item)
        {
            NSStatusBar* statusBar = [NSStatusBar systemStatusBar];
            NSStatusBarButton* button = item.button;
            if (button)
            {
                button.target = nil;
                button.action = NULL;
            }
            [statusBar removeStatusItem:item];

            [queue discardEventsPassingTest:^BOOL (macdrv_event* event){
                return ((event->type == STATUS_ITEM_MOUSE_BUTTON && event->status_item_mouse_button.item == (macdrv_status_item)self) ||
                        (event->type == STATUS_ITEM_MOUSE_MOVE && event->status_item_mouse_move.item == (macdrv_status_item)self));
            }];

            self.item = nil;
        }
    }

    - (void) postButton:(int)buttonNumber down:(int)down count:(int)clickCount atPoint:(CGPoint)point
    {
        macdrv_event* event;

        event = macdrv_create_event(STATUS_ITEM_MOUSE_BUTTON, nil);
        event->status_item_mouse_button.item = (macdrv_status_item)self;
        event->status_item_mouse_button.button = buttonNumber;
        event->status_item_mouse_button.down = down;
        event->status_item_mouse_button.count = clickCount;
        event->status_item_mouse_button.x = floor(point.x);
        event->status_item_mouse_button.y = floor(point.y);
        [queue postEvent:event];
        macdrv_release_event(event);
    }

    - (void) handleButtonAction:(id)sender
    {
        NSEvent* nsevent = [NSApp currentEvent];
        CGPoint point = CGPointZero;
        int buttonNumber = 0;
        int clickCount = 1;

        if (nsevent)
        {
            NSEventType type = [nsevent type];
            CGEventRef cgevent = [nsevent CGEvent];
            if (cgevent)
                point = cgpoint_win_from_mac(CGEventGetLocation(cgevent));

            if (type == NSEventTypeRightMouseDown || type == NSEventTypeRightMouseUp)
                buttonNumber = 1;
            else if (type == NSEventTypeOtherMouseDown || type == NSEventTypeOtherMouseUp)
                buttonNumber = (int)[nsevent buttonNumber];
            else
            {
                buttonNumber = (int)[nsevent buttonNumber];
                if (buttonNumber == 0 && ([nsevent modifierFlags] & NSEventModifierFlagControl))
                    buttonNumber = 1;
            }

            if ([nsevent clickCount] > 1)
                clickCount = (int)[nsevent clickCount];
        }

        [self postButton:buttonNumber down:1 count:clickCount atPoint:point];
        [self postButton:buttonNumber down:0 count:clickCount atPoint:point];
    }

@end


/***********************************************************************
 *              macdrv_create_status_item
 *
 * Creates a new status item in the status bar.
 */
macdrv_status_item macdrv_create_status_item(macdrv_event_queue q)
{
    WineEventQueue* queue = (WineEventQueue*)q;
    __block WineStatusItem* statusItem;

    OnMainThread(^{
        statusItem = [[WineStatusItem alloc] initWithEventQueue:queue];
    });

    return (macdrv_status_item)statusItem;
}

/***********************************************************************
 *              macdrv_destroy_status_item
 *
 * Removes a status item previously returned by
 * macdrv_create_status_item() from the status bar and destroys it.
 */
void macdrv_destroy_status_item(macdrv_status_item s)
{
    WineStatusItem* statusItem = (WineStatusItem*)s;

    OnMainThreadAsync(^{
        [statusItem removeFromStatusBar];
        [statusItem release];
    });
}

/***********************************************************************
 *              macdrv_set_status_item_image
 *
 * Sets the image for a status item.  If cgimage is NULL, clears the
 * image of the status item (leaving it a blank spot on the menu bar).
 */
void macdrv_set_status_item_image(macdrv_status_item s, CGImageRef cgimage)
{
    WineStatusItem* statusItem = (WineStatusItem*)s;

    if (!statusItem) return;
    if (cgimage) CGImageRetain(cgimage);

    OnMainThreadAsync(^{
        NSImage* image = nil;
        if (cgimage)
        {
            NSSize size;
            CGFloat thickness = [[NSStatusBar systemStatusBar] thickness];
            CGFloat maxSize = thickness > 4.0 ? thickness - 4.0 : thickness;

            image = [[NSImage alloc] initWithCGImage:cgimage size:NSZeroSize];
            CGImageRelease(cgimage);
            size = [image size];
            if (size.width > 0.0 && size.height > 0.0 && (size.width > maxSize || size.height > maxSize))
            {
                CGFloat scale = MIN(maxSize / size.width, maxSize / size.height);
                [image setSize:NSMakeSize(floor(size.width * scale), floor(size.height * scale))];
            }
        }
        [statusItem setImage:image];
        [image release];
    });
}

/***********************************************************************
 *              macdrv_set_status_item_tooltip
 *
 * Sets the tooltip string for a status item.  If cftip is NULL, clears
 * the tooltip string for the status item.
 */
void macdrv_set_status_item_tooltip(macdrv_status_item s, CFStringRef cftip)
{
    WineStatusItem* statusItem = (WineStatusItem*)s;
    NSString* tipCopy = nil;

    if (!statusItem) return;
    if (cftip && [(NSString*)cftip length])
        tipCopy = [(NSString*)cftip copy];

    OnMainThreadAsync(^{
        [statusItem setToolTip:tipCopy];
        [tipCopy release];
    });
}
