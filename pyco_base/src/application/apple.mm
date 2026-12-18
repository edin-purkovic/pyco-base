// application_apple.mm - macOS only: the parts of a window AppKit alone can answer. The
// custom titlebar SDL has no API for, and the presentation of a CPU image on a window, which
// Cocoa has no framebuffer for. Objective-C++ under ARC; compiled by the CMake target on
// Apple, not part of the pyco_base.cpp unity build.
//
// A custom titlebar keeps the system window (and its close / minimize / zoom buttons) but
// hides the title, makes the titlebar transparent and lets the content view extend under
// it, so the app draws the bar itself. SDL rewrites the style mask on fullscreen and on
// border / resizable toggles; application.cpp re-applies this afterwards.

#include "internal.h"
#import <Carbon/Carbon.h> // the current layout's characters for a key, which a case presses a menu item's shortcut with
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <objc/runtime.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

// A taller titlebar than the system's, with the standard buttons centred in it and indented
// from the left by the same margin they get on top. Setting the frames once is not enough:
// the titlebar view runs AppKit's own layout on first display, on resize and on button hover,
// and every pass puts the buttons back where the system wants them. So this object owns the
// geometry for the window's lifetime - it observes the frames AppKit resets and re-applies
// its own, which converges because a frame that is already right is never touched. Electron
// holds its trafficLightPosition the same way. It hangs off the NSWindow as an associated
// object, so it lives exactly as long as the window does.
//
// Setting one button's frame can make AppKit synchronously re-lay a *sibling* out, so a
// single fixing pass can un-fix a button it already placed - which is exactly how the zoom
// button alone sat high on a window's first frame. A notification arriving during a pass is
// therefore remembered and answered with another pass, never dropped; the loop stops the
// moment a pass finds nothing left to touch, and is capped in case an AppKit release decides
// to fight every set (the next notification retries anyway).
@interface PycoTitlebarLayout : NSObject
{
    CGFloat _system_button_x[3]; // AppKit's x positions, captured before the first pass moves them: re-applying stays idempotent
    BOOL _system_button_x_captured;
}
@property(nonatomic, weak) NSWindow *window;
@property(nonatomic) CGFloat height;
@property(nonatomic) BOOL applying;
@property(nonatomic) BOOL reapply;
- (void)apply;
@end

@implementation PycoTitlebarLayout

- (void)frameChanged:(NSNotification *)notification
{
    PYCO_UNUSED(notification);
    [self apply];
}

- (void)apply
{
    if (self.applying)
    {
        self.reapply = YES; // AppKit moved something while a pass was running; answer with another pass
        return;
    }
    self.applying = YES;
    for (uint32_t pass = 0; pass < 8; pass++)
    {
        self.reapply = NO;
        [self applyPass];
        if (!self.reapply)
        {
            break;
        }
    }
    if (self.reapply)
    {
        // Every synchronous pass was overridden: inside AppKit's own layout, setting a
        // titlebar widget's frame is a silent no-op - and a refused set changes nothing, so
        // it posts no notification that would retry it. Run once more on the next runloop
        // turn, after that layout has finished; a set outside the layout sticks.
        [NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(apply) object:nil];
        [self performSelector:@selector(apply) withObject:nil afterDelay:0.0];
    }
    self.applying = NO;
}

- (void)applyPass
{
    if (self.height <= 0.0)
    {
        return;
    }
    NSWindow *nswindow = self.window;
    // In fullscreen the buttons live in AppKit's own overlay; leave them alone there.
    // application.cpp re-applies on fullscreen exit, and the observers keep holding after.
    if (!nswindow || !(nswindow.styleMask & NSWindowStyleMaskTitled) || (nswindow.styleMask & NSWindowStyleMaskFullScreen))
    {
        return;
    }
    NSButton *buttons[3] = {[nswindow standardWindowButton:NSWindowCloseButton],
                            [nswindow standardWindowButton:NSWindowMiniaturizeButton],
                            [nswindow standardWindowButton:NSWindowZoomButton]};
    NSView *titlebar = buttons[0] ? buttons[0].superview : nil;
    NSView *container = titlebar ? titlebar.superview : nil;
    NSView *theme_frame = container ? container.superview : nil;
    if (!theme_frame)
    {
        return;
    }

    if (!_system_button_x_captured)
    {
        for (uint32_t index = 0; index < 3; index++)
        {
            _system_button_x[index] = buttons[index] ? buttons[index].frame.origin.x : 0.0;
        }
        _system_button_x_captured = YES;
    }

    // Centred vertically, and indented from the left by that same margin - a taller bar that
    // keeps the system's 7-point inset reads as if the buttons slid into the corner. The
    // buttons keep AppKit's spacing between them.
    CGFloat wanted = self.height;
    CGFloat margin = buttons[0] ? (wanted - NSHeight(buttons[0].frame)) * 0.5 : 0.0;

    // The container spans only the button cluster, never the whole bar: everything the
    // titlebar container covers is a native titlebar to AppKit, so clicks there drag the
    // window and never reach the app's own controls drawn in the bar. Electron sizes its
    // traffic-light container the same way. It stays anchored to the top of the theme
    // frame, whichever way that frame's coordinates run.
    CGFloat cluster = margin;
    for (uint32_t index = 0; index < 3; index++)
    {
        if (buttons[index])
        {
            cluster = _system_button_x[index] - _system_button_x[0] + margin + NSWidth(buttons[index].frame);
        }
    }
    cluster += margin;

    CGRect container_frame = container.frame;
    container_frame.size.width = cluster;
    container_frame.size.height = wanted;
    container_frame.origin.x = 0.0;
    container_frame.origin.y = theme_frame.flipped ? 0.0 : NSMaxY(theme_frame.bounds) - wanted;
    if (!NSEqualRects(container.frame, container_frame))
    {
        container.frame = container_frame;
        if (!NSEqualRects(container.frame, container_frame))
        {
            self.reapply = YES; // refused: AppKit is mid-layout and overrode the set in place
        }
    }
    if (!NSEqualRects(titlebar.frame, container.bounds))
    {
        titlebar.frame = container.bounds;
        if (!NSEqualRects(titlebar.frame, container.bounds))
        {
            self.reapply = YES;
        }
    }
    titlebar.clipsToBounds = NO;

    for (uint32_t index = 0; index < 3; index++)
    {
        if (!buttons[index])
        {
            continue;
        }
        CGRect button_frame = buttons[index].frame;
        button_frame.origin.x = _system_button_x[index] - _system_button_x[0] + margin;
        button_frame.origin.y = (wanted - NSHeight(button_frame)) * 0.5;
        if (!NSEqualRects(buttons[index].frame, button_frame))
        {
            buttons[index].frame = button_frame;
            if (!NSEqualRects(buttons[index].frame, button_frame))
            {
                self.reapply = YES;
            }
        }
    }
}

- (void)dealloc
{
    [NSObject cancelPreviousPerformRequestsWithTarget:self];
    [[NSNotificationCenter defaultCenter] removeObserver:self];
}

@end

// ---- the window surface ------------------------------------------------------
// Cocoa keeps no framebuffer for its windows, so a CPU image is presented the way
// every other frame reaches a Mac screen: a layer of the window's own, one drawable
// per frame, one blit into it. SDL's metal view carries the CAMetalLayer and keeps
// its drawable size in step with the window; it answers hitTest: with nil, so it
// takes no mouse event and the titlebar's drag decisions are untouched by it.
//
// What the drawable costs is a swizzle: a layer takes BGRA8 and nothing else in eight
// bits, and a blit encoder converts nothing. The pass that writes the staging buffer
// does it, so the image is read once either way. Three buffers, because the frame the
// CPU is filling must not be one the GPU is still reading - nextDrawable paces the
// loop to the display, which is the vertical sync the software backend used to get
// from SDL's renderer.
static const NSUInteger _SURFACE_FRAMES_IN_FLIGHT = 3;

@interface PycoWindowSurface : NSObject
{
    id<MTLBuffer> _staging[_SURFACE_FRAMES_IN_FLIGHT];
}
@property(nonatomic, strong) id<MTLDevice> device;
@property(nonatomic, strong) id<MTLCommandQueue> queue;
@property(nonatomic, strong) CAMetalLayer *layer;
@property(nonatomic, strong) dispatch_semaphore_t in_flight;
@property(nonatomic) SDL_MetalView view;
@property(nonatomic) NSUInteger length; // the bytes each staging buffer holds; 0 until the first frame
@property(nonatomic) NSUInteger next;
- (id<MTLBuffer>)stagingOfLength:(NSUInteger)length;
@end

@implementation PycoWindowSurface

// The buffer for this frame, all three re-made when the window's size changes.
- (id<MTLBuffer>)stagingOfLength:(NSUInteger)length
{
    if (self.length != length)
    {
        for (NSUInteger index = 0; index < _SURFACE_FRAMES_IN_FLIGHT; index++)
        {
            _staging[index] = nil;
        }
        self.length = length;
    }
    NSUInteger index = self.next;
    self.next = (index + 1) % _SURFACE_FRAMES_IN_FLIGHT;
    if (!_staging[index])
    {
        _staging[index] = [self.device newBufferWithLength:length options:MTLResourceStorageModeShared];
    }
    return _staging[index];
}

@end

namespace pyco
{
    namespace application
    {

        static const char _titlebar_layout_key = 0; // associated-object key: the address is the identity
        static const char _drag_window_key = 0;     // on the NSWindow: the SDL_Window whose hit test decides a press's window drag

        static NSWindow *_nswindow(SDL_Window *window)
        {
            return (__bridge NSWindow *)SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
        }

        // **The window the window server shows at a desktop point**. SDL's
        // desktop is the top left of the primary display and Cocoa's screen the bottom left, so
        // the point is turned over the primary screen's height; the answer is the window
        // server's number, matched to the process's own SDL windows - so another application's
        // window, the desktop, and every point no window of ours is shown at answer null, and a
        // hidden window is never named.
        SDL_Window *_apple_window_at(float32_t x, float32_t y, SDL_Window *below)
        {
            @autoreleasepool
            {
                NSArray<NSScreen *> *screens = [NSScreen screens];
                if (screens.count == 0)
                {
                    return nullptr;
                }
                NSPoint point = NSMakePoint((CGFloat)x, NSMaxY(screens[0].frame) - (CGFloat)y);
                NSWindow *under = below ? _nswindow(below) : nil;
                NSInteger number = [NSWindow windowNumberAtPoint:point belowWindowWithWindowNumber:under ? under.windowNumber : 0];
                if (number <= 0)
                {
                    return nullptr;
                }
                int count = 0;
                SDL_Window **windows = SDL_GetWindows(&count);
                SDL_Window *found = nullptr;
                for (int index = 0; windows && index < count && !found; index++)
                {
                    NSWindow *candidate = _nswindow(windows[index]);
                    found = candidate && candidate.windowNumber == number ? windows[index] : nullptr;
                }
                SDL_free(windows);
                return found;
            }
        }

        // AppKit treats the part of a view overlapping the window's titlebar band as a
        // native titlebar for DRAGGING, independent of movableByWindowBackground and of the
        // SDL hit-test machinery: the click is still delivered (a tab still selects), but a
        // click-drag there moves the window at the OS level. The gate is the hit view's
        // mouseDownCanMoveWindow, which SDL's content view answers with a blanket YES - and
        // AppKit caches that answer when the view joins the window, so overriding it after
        // the fact changes nothing (which is why Chromium's static NO works and a dynamic
        // swap does not). NSWindow.movable is the gate that can be driven -
        // but the band drag is initiated by the WindowServer OUT OF PROCESS (an unresponsive
        // app's window still moves), so the value sampled for a press is whatever the server
        // had BEFORE it: setting it at mouse-down lands one press late, which showed up as
        // every drag behaving like the previous one. The state has to be right before the
        // press, so a local event monitor keeps it synced to the HOVER: on every mouse move
        // over one of our windows it answers the app's hit test at the pointer - NO where a
        // control owns a coming gesture (the whole tab drags, not just the sliver under the
        // band), YES where the app said draggable and over AppKit's own chrome (the traffic
        // lights). This is the same reason SDL toggles movableByWindowBackground from hover;
        // SDL's own motion events cannot drive it, because SDL drops exactly the motions
        // over draggable regions. Motions during a held drag are leftMouseDragged, which the
        // monitor deliberately ignores: the state is frozen for the whole gesture, so a tab
        // drag crossing empty bar space is never handed to the OS mid-flight.
        static id _drag_monitor = nil;

        static void _install_drag_monitor()
        {
            if (_drag_monitor)
            {
                return;
            }
            _drag_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskMouseMoved | NSEventMaskLeftMouseDown
                                                                  handler:^NSEvent *(NSEvent *event) {
                                                                    NSWindow *nswindow = event.window;
                                                                    NSValue *stored = nswindow ? objc_getAssociatedObject(nswindow, &_drag_window_key) : nil;
                                                                    NSView *content = nswindow.contentView;
                                                                    if (!stored || !content)
                                                                    {
                                                                        return event; // not a custom-titlebar window of ours
                                                                    }
                                                                    NSView *frame_view = content.superview;
                                                                    NSView *hit = frame_view ? [frame_view hitTest:event.locationInWindow] : nil;
                                                                    BOOL movable = YES; // AppKit's own chrome keeps its native behaviour
                                                                    if (!hit || hit == content || [hit isDescendantOf:content])
                                                                    {
                                                                        NSPoint location = [content convertPoint:event.locationInWindow fromView:nil];
                                                                        float32_t x = (float32_t)location.x;
                                                                        float32_t y = (float32_t)(NSHeight(content.bounds) - location.y); // top-left origin, the hit test's convention
                                                                        movable = _hit_test_draggable((SDL_Window *)stored.pointerValue, x, y) ? YES : NO;
                                                                    }
                                                                    if (nswindow.movable != movable)
                                                                    {
                                                                        nswindow.movable = movable;
                                                                    }
                                                                    return event;
                                                                  }];
        }

        void _apple_set_custom_titlebar(SDL_Window *window, bool enabled)
        {
            @autoreleasepool
            {
                NSWindow *nswindow = _nswindow(window);
                if (!nswindow)
                {
                    return;
                }
                if (enabled)
                {
                    nswindow.styleMask |= NSWindowStyleMaskFullSizeContentView;
                    nswindow.titlebarAppearsTransparent = YES;
                    nswindow.titleVisibility = NSWindowTitleHidden;
                }
                else
                {
                    nswindow.styleMask &= ~NSWindowStyleMaskFullSizeContentView;
                    nswindow.titlebarAppearsTransparent = NO;
                    nswindow.titleVisibility = NSWindowTitleVisible;
                }
                // Only a full-size content view has content under the titlebar band, so only
                // there does a press need the per-press movable decision (see the monitor
                // above); a normal window keeps AppKit's stock behaviour.
                if (enabled)
                {
                    objc_setAssociatedObject(nswindow, &_drag_window_key, [NSValue valueWithPointer:window], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                    _install_drag_monitor();
                }
                else
                {
                    objc_setAssociatedObject(nswindow, &_drag_window_key, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                    nswindow.movable = YES; // whatever the last press decided, a stock window is movable
                }
            }
        }

        void _apple_set_titlebar_height(SDL_Window *window, float32_t height)
        {
            @autoreleasepool
            {
                NSWindow *nswindow = _nswindow(window);
                if (!nswindow || !(nswindow.styleMask & NSWindowStyleMaskTitled))
                {
                    return;
                }
                PycoTitlebarLayout *layout = objc_getAssociatedObject(nswindow, &_titlebar_layout_key);

                if (height <= 0.0f)
                {
                    if (layout)
                    {
                        [[NSNotificationCenter defaultCenter] removeObserver:layout];
                        objc_setAssociatedObject(nswindow, &_titlebar_layout_key, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                        // AppKit's next layout pass restores the system geometry it kept wanting.
                        nswindow.contentView.superview.needsLayout = YES;
                    }
                    return;
                }

                // The system height, computed from the style mask rather than the live window -
                // once the container is grown, the live window no longer reports it. The buttons
                // have to fit, so nothing shorter is accepted.
                CGRect probe_content = CGRectMake(0.0, 0.0, 800.0, 600.0);
                CGRect probe_frame = [NSWindow frameRectForContentRect:probe_content styleMask:nswindow.styleMask & ~NSWindowStyleMaskFullSizeContentView];
                CGFloat system = probe_frame.size.height - probe_content.size.height;
                CGFloat wanted = height;
                if (wanted < system)
                {
                    wanted = system;
                }

                if (!layout)
                {
                    layout = [PycoTitlebarLayout new];
                    layout.window = nswindow;
                    objc_setAssociatedObject(nswindow, &_titlebar_layout_key, layout, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                }

                // Registered fresh on every call: a style-mask rewrite can hand out new titlebar
                // view instances, and an observer bound to the old ones never fires again.
                // application.cpp re-applies after every rewrite, so this call is the refresh point.
                NSNotificationCenter *center = [NSNotificationCenter defaultCenter];
                [center removeObserver:layout];
                [center addObserver:layout selector:@selector(frameChanged:) name:NSWindowDidResizeNotification object:nswindow];
                NSButton *close_button = [nswindow standardWindowButton:NSWindowCloseButton];
                NSView *titlebar = close_button ? close_button.superview : nil;
                NSView *container = titlebar ? titlebar.superview : nil;
                NSView *views[5] = {titlebar, container,
                                    close_button,
                                    [nswindow standardWindowButton:NSWindowMiniaturizeButton],
                                    [nswindow standardWindowButton:NSWindowZoomButton]};
                for (uint32_t index = 0; index < PYCO_COUNT_OF(views); index++)
                {
                    if (!views[index])
                    {
                        continue;
                    }
                    views[index].postsFrameChangedNotifications = YES;
                    [center addObserver:layout selector:@selector(frameChanged:) name:NSViewFrameDidChangeNotification object:views[index]];
                }

                layout.height = wanted;
                [layout apply];
            }
        }

        void _apple_titlebar_metrics(SDL_Window *window, float32_t *height, float32_t *left_inset)
        {
            *height = 0.0f;
            *left_inset = 0.0f;
            @autoreleasepool
            {
                NSWindow *nswindow = _nswindow(window);
                if (!nswindow || !(nswindow.styleMask & NSWindowStyleMaskTitled))
                {
                    return;
                }
                // contentLayoutRect excludes the titlebar whether or not the content view runs under it
                *height = (float32_t)(nswindow.frame.size.height - nswindow.contentLayoutRect.size.height);
                NSButton *close_button = [nswindow standardWindowButton:NSWindowCloseButton];
                NSButton *zoom_button = [nswindow standardWindowButton:NSWindowZoomButton];
                if (close_button && zoom_button)
                {
                    *left_inset = (float32_t)(NSMaxX(zoom_button.frame) + NSMinX(close_button.frame)); // the three buttons plus the same padding on both sides
                }
            }
        }

        bool _apple_surface_init(SDL_Window *window, void **platform)
        {
            *platform = nullptr;
            @autoreleasepool
            {
                id<MTLDevice> device = MTLCreateSystemDefaultDevice();
                if (!device)
                {
                    set_error("application: no Metal device to present this window with");
                    return false;
                }
                SDL_MetalView view = SDL_Metal_CreateView(window);
                if (!view)
                {
                    set_error("application: SDL_Metal_CreateView failed: %s", SDL_GetError());
                    return false;
                }
                CAMetalLayer *layer = (__bridge CAMetalLayer *)SDL_Metal_GetLayer(view);
                if (!layer)
                {
                    SDL_Metal_DestroyView(view);
                    set_error("application: the metal view has no layer: %s", SDL_GetError());
                    return false;
                }
                layer.device = device;
                layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
                layer.framebufferOnly = NO; // a blit writes into the drawable; only an attachment may keep this on
                PycoWindowSurface *surface = [[PycoWindowSurface alloc] init];
                surface.device = device;
                surface.queue = [device newCommandQueue];
                surface.layer = layer;
                surface.view = view;
                surface.in_flight = dispatch_semaphore_create((long)_SURFACE_FRAMES_IN_FLIGHT);
                if (!surface.queue)
                {
                    SDL_Metal_DestroyView(view);
                    set_error("application: no Metal command queue to present this window with");
                    return false;
                }
                *platform = (void *)CFBridgingRetain(surface);
                return true;
            }
        }

        void _apple_surface_free(void *platform)
        {
            @autoreleasepool
            {
                PycoWindowSurface *surface = (PycoWindowSurface *)CFBridgingRelease(platform);
                // Every frame in flight holds a staging buffer and the drawable it is blitting
                // into; the view goes with them, so wait the queue out before it does. Taking
                // every count is the wait; they are all given back, because libdispatch traps
                // on a semaphore released for less than it was created with.
                for (NSUInteger index = 0; index < _SURFACE_FRAMES_IN_FLIGHT; index++)
                {
                    dispatch_semaphore_wait(surface.in_flight, DISPATCH_TIME_FOREVER);
                }
                for (NSUInteger index = 0; index < _SURFACE_FRAMES_IN_FLIGHT; index++)
                {
                    dispatch_semaphore_signal(surface.in_flight);
                }
                SDL_Metal_DestroyView(surface.view);
            }
        }

        bool _apple_surface_present(void *platform, const uint8_t *pixels, uint32_t width, uint32_t height)
        {
            @autoreleasepool
            {
                PycoWindowSurface *surface = (__bridge PycoWindowSurface *)platform;
                CAMetalLayer *layer = surface.layer;
                CGSize size = CGSizeMake((CGFloat)width, (CGFloat)height);
                if (layer.drawableSize.width != size.width || layer.drawableSize.height != size.height)
                {
                    // The rasterised image is what there is: a drawable of its size is scaled
                    // into the view for the frame a resize is ahead of, never blitted short.
                    layer.drawableSize = size;
                }
                NSUInteger length = (NSUInteger)width * (NSUInteger)height * 4;
                dispatch_semaphore_wait(surface.in_flight, DISPATCH_TIME_FOREVER);
                id<MTLBuffer> staging = [surface stagingOfLength:length];
                if (!staging)
                {
                    dispatch_semaphore_signal(surface.in_flight);
                    set_error("application: out of Metal memory for a %u x %u window image", width, height);
                    return false;
                }
                // RGBA8 straight into BGRA8: red and blue traded, green and alpha where they
                // are. Little-endian, so a pixel reads as 0xAABBGGRR and must write 0xAARRGGBB.
                const uint32_t *source = (const uint32_t *)pixels;
                uint32_t *destination = (uint32_t *)staging.contents;
                size_t count = (size_t)width * (size_t)height;
                for (size_t pixel_index = 0; pixel_index < count; pixel_index++)
                {
                    uint32_t value = source[pixel_index];
                    destination[pixel_index] = (value & 0xFF00FF00u) | ((value & 0x00FF0000u) >> 16) | ((value & 0x000000FFu) << 16);
                }
                id<CAMetalDrawable> drawable = [layer nextDrawable];
                if (!drawable)
                {
                    // Occluded, minimised, or the pool timed out: the frame is dropped, not an error.
                    dispatch_semaphore_signal(surface.in_flight);
                    return true;
                }
                id<MTLCommandBuffer> commands = [surface.queue commandBuffer];
                id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
                [blit copyFromBuffer:staging
                           sourceOffset:0
                      sourceBytesPerRow:(NSUInteger)width * 4
                    sourceBytesPerImage:length
                             sourceSize:MTLSizeMake(width, height, 1)
                              toTexture:drawable.texture
                       destinationSlice:0
                       destinationLevel:0
                      destinationOrigin:MTLOriginMake(0, 0, 0)];
                [blit endEncoding];
                [commands presentDrawable:drawable];
                dispatch_semaphore_t in_flight = surface.in_flight;
                [commands addCompletedHandler:^(id<MTLCommandBuffer> completed) {
                  PYCO_UNUSED(completed);
                  dispatch_semaphore_signal(in_flight);
                }];
                [commands commit];
                return true;
            }
        }

        // ---- the wheel's source --------------------------------------------------
        // SDL 3.4 reads hasPreciseScrollingDeltas to scale a scroll's deltas and then drops it,
        // so its wheel event cannot say what made it - and AppKit says outright. SDL pushes the
        // wheel event synchronously inside AppKit's dispatch of the scroll it was made from
        // (Cocoa_HandleMouseWheel -> SDL_SendMouseWheel -> SDL_PushEvent -> the event watches),
        // so a watch reads that scroll as [NSApp currentEvent] and hands it, with the event, to
        // `_wheel_source_observe` (events.cpp), which decides whether this event is the one SDL
        // made of it and records its source if so - and, of a precise scroll, its travel in
        // points, the scrolling deltas as AppKit holds them and not SDL's tenth of them.
        // The day SDL carries a source on the event, this goes and the
        // translation reads that.
        static NSEvent *_wheel_scroll_claimed = nil; // the scroll the last recorded event was made from, held so its address cannot be a newer scroll's while state names it

        // AppKit's phases are bits; events.cpp keeps them without AppKit.
        static_assert(APPKIT_PHASE_BEGAN == NSEventPhaseBegan, "AppKit's phases moved");
        static_assert(APPKIT_PHASE_STATIONARY == NSEventPhaseStationary, "AppKit's phases moved");
        static_assert(APPKIT_PHASE_CHANGED == NSEventPhaseChanged, "AppKit's phases moved");
        static_assert(APPKIT_PHASE_ENDED == NSEventPhaseEnded, "AppKit's phases moved");
        static_assert(APPKIT_PHASE_CANCELLED == NSEventPhaseCancelled, "AppKit's phases moved");
        static_assert(APPKIT_PHASE_MAY_BEGIN == NSEventPhaseMayBegin, "AppKit's phases moved");

        // **A swipe's number** is kept from every scroll AppKit hands the
        // application, because SDL drops the ones that travel nowhere - the touch, the lift, a
        // cancel and the glide's end are exactly those - and the watch below sees only what SDL
        // made. **The order**: SDL is handed each scroll first, in its own
        // -[SDL3Application sendEvent:], but makes only the pointer's motion of it there; the
        // local monitors run next, in -[NSApplication sendEvent:]; and SDL's wheel event is made
        // last, in the window's dispatch, by the listener its view hands the scroll on to
        // (-[SDL3Cocoa_WindowListener scrollWheel:]) - which pushes it and so runs the watch. The
        // number the watch reads is already this scroll's. The step is the same for a scroll
        // seen twice as for one seen once, so nothing rests on how often AppKit hands a monitor
        // one event.
        static id _wheel_gesture_monitor = nil;

        static bool SDLCALL _wheel_watch(void *user_data, SDL_Event *event)
        {
            PYCO_UNUSED(user_data);
            // A watch's answer is ignored, and NSApp is the main thread's alone: an event pushed
            // on any other thread records nothing and reads unknown.
            if (event->type != SDL_EVENT_MOUSE_WHEEL || ![NSThread isMainThread])
            {
                return true;
            }
            @autoreleasepool
            {
                NSEvent *current = NSApp.currentEvent;
                if (!current || current.type != NSEventTypeScrollWheel)
                {
                    return true;
                }
                appkit_scroll_t scroll = {
                    .identity = (__bridge const void *)current,
                    .precise = current.hasPreciseScrollingDeltas ? true : false,
                    .phase = (uint32_t)current.phase,
                    .momentum_phase = (uint32_t)current.momentumPhase,
                    .delta_x = current.deltaX,
                    .delta_y = current.deltaY,
                    .scrolling_delta_x = current.scrollingDeltaX,
                    .scrolling_delta_y = current.scrollingDeltaY,
                };
                if (_wheel_source_observe(scroll, event->wheel.timestamp, event->wheel.x, event->wheel.y))
                {
                    _wheel_scroll_claimed = current;
                }
            }
            return true;
        }

        bool _apple_application_active()
        {
            @autoreleasepool
            {
                return NSApp.isActive ? true : false;
            }
        }

        // ---- the wait, and what wakes it ------------------------------------
        // The loop asleep in the OS. A peek of the application's queue: until an event is in it
        // or the time is up, and **nothing is dequeued** - SDL's pump, which the loop calls when
        // this returns, stays the one place an event is taken and handled. Inside it AppKit
        // runs the main run loop in its default mode, as SDL's own pump does: timers of that
        // mode fire, the main queue is served, a clipboard provider is asked.
        //
        // Two doors and not one with a sign: a wait with no end is asked for by name, and a
        // time that is nothing or less is a date already past, which AppKit answers at once.
        bool _apple_wait(float64_t seconds)
        {
            @autoreleasepool
            {
                return [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate dateWithTimeIntervalSinceNow:seconds] inMode:NSDefaultRunLoopMode dequeue:NO] != nil;
            }
        }

        bool _apple_wait_endless()
        {
            @autoreleasepool
            {
                return [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate distantFuture] inMode:NSDefaultRunLoopMode dequeue:NO] != nil;
            }
        }

        // An application-defined event into that queue, from any thread (AppKit says it may be
        // posted from one, and SDL posts its own wake so): the very event SDL's wake is
        // (SDL_cocoaevents.m, Cocoa_SendWakeupEvent), so what SDL's pump and AppKit make of it
        // is known - it is taken off the queue and nothing more. A wait that begins after it
        // still finds it there, which is the whole of why no wake is lost.
        void _apple_wake_post()
        {
            @autoreleasepool
            {
                NSEvent *event = [NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSMakePoint(0, 0) modifierFlags:0 timestamp:0.0 windowNumber:0 context:nil subtype:0 data1:0 data2:0];
                [NSApp postEvent:event atStart:YES];
            }
        }

        // ---- a signal that asks for quit ---------------------------------------------------------
        // SDL takes SIGINT and SIGTERM where nobody had (SDL_quit.c): its handler raises a flag,
        // and the pump after it sends the quit. A loop asleep in the wait above has no pump
        // after it - the wait is not interrupted - so the signal has to wake it. A handler of
        // pyco base's stands in front of SDL's: it calls SDL's **first**, so the flag is up before
        // anything wakes, whichever thread took the signal, and then writes one byte to a pipe.
        // Nothing else is safe in a handler - the wake's post allocates and locks - so a
        // dispatch source reads the pipe and wakes from a thread of its own.
        //
        // The pipe and the source are the **process's**, made the first time and never given
        // back: a handler may be running on another thread while `shutdown` runs, and a pipe
        // closed under it is a descriptor somebody else may by then have been handed. The pipe
        // does not block - a full one is a wake already owed - and neither end is inherited by
        // a process this one starts. The handler keeps errno.
        static const int _SIGNALS[2] = {SIGINT, SIGTERM};
        static struct sigaction _signal_before[2];
        static struct sigaction _signal_sdl[2]; // SDL's own, called first by the handler and put back at `remove`
        static bool _signal_chained[2];
        static int _signal_pipe[2] = {-1, -1};
        static dispatch_source_t _signal_source;

        static void _signal_handler(int signal_number)
        {
            int saved = errno;
            for (int signal_index = 0; signal_index < 2; signal_index++)
            {
                if (_SIGNALS[signal_index] == signal_number && (_signal_sdl[signal_index].sa_flags & SA_SIGINFO) == 0 && _signal_sdl[signal_index].sa_handler != SIG_DFL && _signal_sdl[signal_index].sa_handler != SIG_IGN)
                {
                    _signal_sdl[signal_index].sa_handler(signal_number);
                }
            }
            char byte = 1;
            (void)write(_signal_pipe[1], &byte, 1);
            errno = saved;
        }

        void _apple_signal_note()
        {
            for (int signal_index = 0; signal_index < 2; signal_index++)
            {
                sigaction(_SIGNALS[signal_index], nullptr, &_signal_before[signal_index]);
            }
        }

        void _apple_signal_install()
        {
            if (_signal_pipe[0] < 0)
            {
                if (pipe(_signal_pipe) != 0)
                {
                    _signal_pipe[0] = _signal_pipe[1] = -1;
                    log_warn("application: a signal will not wake a loop that is asleep, pipe failed");
                    return;
                }
                for (int end = 0; end < 2; end++)
                {
                    fcntl(_signal_pipe[end], F_SETFL, fcntl(_signal_pipe[end], F_GETFL) | O_NONBLOCK);
                    fcntl(_signal_pipe[end], F_SETFD, fcntl(_signal_pipe[end], F_GETFD) | FD_CLOEXEC);
                }
                int read_end = _signal_pipe[0];
                _signal_source = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)read_end, 0, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
                dispatch_source_set_event_handler(_signal_source, ^{
                  char bytes[32];
                  while (read(read_end, bytes, sizeof(bytes)) > 0)
                  {
                  }
                  _wake(); // nothing, where no application is up
                });
                dispatch_resume(_signal_source);
            }
            // Only where SDL took the signal: it had the default, and now it has a handler. A
            // program with a handler of its own keeps it, SDL having left it alone, and owns
            // how its loop hears of it.
            for (int signal_index = 0; signal_index < 2; signal_index++)
            {
                struct sigaction current;
                sigaction(_SIGNALS[signal_index], nullptr, &current);
                bool had_default = (_signal_before[signal_index].sa_flags & SA_SIGINFO) == 0 && _signal_before[signal_index].sa_handler == SIG_DFL;
                bool sdl_took = (current.sa_flags & SA_SIGINFO) == 0 && current.sa_handler != SIG_DFL && current.sa_handler != SIG_IGN;
                _signal_chained[signal_index] = false;
                if (had_default && sdl_took)
                {
                    _signal_sdl[signal_index] = current;
                    struct sigaction chained = current;
                    chained.sa_handler = _signal_handler;
                    _signal_chained[signal_index] = sigaction(_SIGNALS[signal_index], &chained, nullptr) == 0;
                }
            }
        }

        void _apple_signal_remove()
        {
            for (int signal_index = 0; signal_index < 2; signal_index++)
            {
                if (!_signal_chained[signal_index])
                {
                    continue;
                }
                struct sigaction current;
                sigaction(_SIGNALS[signal_index], nullptr, &current);
                if ((current.sa_flags & SA_SIGINFO) == 0 && current.sa_handler == _signal_handler)
                {
                    sigaction(_SIGNALS[signal_index], &_signal_sdl[signal_index], nullptr); // SDL_Quit takes its own away only where it finds its own
                }
                _signal_chained[signal_index] = false;
            }
        }

        void _apple_wheel_watch_install()
        {
            if (!SDL_AddEventWatch(_wheel_watch, nullptr))
            {
                // Nothing is lost but the source: every wheel event reads unknown, and the ui core
                // infers what made it as it did before there was a source to read.
                log_warn("application: no wheel source on this run, SDL_AddEventWatch failed: %s", SDL_GetError());
            }
            if (!_wheel_gesture_monitor)
            {
                _wheel_gesture_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskScrollWheel
                                                                               handler:^NSEvent *(NSEvent *event) {
                                                                                 _wheel_gesture_note((uint32_t)event.phase, (uint32_t)event.momentumPhase);
                                                                                 return event;
                                                                               }];
            }
        }

        void _apple_wheel_watch_remove()
        {
            SDL_RemoveEventWatch(_wheel_watch, nullptr);
            _wheel_scroll_claimed = nil;
            if (_wheel_gesture_monitor)
            {
                [NSEvent removeMonitor:_wheel_gesture_monitor];
                _wheel_gesture_monitor = nil;
            }
        }

        // ---- a drag's pasteboard ---------------------------------
        // What a drag from another application carries is on the drag pasteboard for as long as
        // the drag is in flight - and after it, until the next one - readable by name. SDL reads
        // it only at the drop; this reads it at the drag's begin, so that a target can decide by
        // what is dragged while the drag hovers. **It mirrors what SDL 3.4 takes at a drop**
        // (`performDragOperation:` in SDL_cocoawindow.m), question for question: the first of
        // NSFilenamesPboardType and NSPasteboardTypeString the pasteboard has - so files where
        // there are files, and a path is never text beside them - the files as that property
        // list names them, each alias resolved as SDL resolves it, or the string as it is. The
        // mirror is checked at every drop where both are known (`_drop_agrees`), and a drop is
        // SDL's whatever was read: after an SDL update, a warning that the two differ is the sign
        // that this no longer mirrors it.
        //
        // The pasteboard is named, null being the drag pasteboard, so that the reader is checked
        // against a pasteboard of a case's own - never the general one, which is the clipboard,
        // and never a drag's.

        // The pasteboard type SDL asks a drop for its files by, named by its string: AppKit's
        // constant for it (NSFilenamesPboardType) is deprecated, and what is mirrored here is
        // SDL's question, which is asked by that name.
        static NSString *const _FILENAMES_TYPE = @"NSFilenamesPboardType";

        static NSPasteboard *_pasteboard(const char *name)
        {
            return name ? [NSPasteboard pasteboardWithName:[NSString stringWithUTF8String:name]] : [NSPasteboard pasteboardWithName:NSPasteboardNameDrag];
        }

        int64_t _apple_drag_change_count()
        {
            @autoreleasepool
            {
                return (int64_t)[[NSPasteboard pasteboardWithName:NSPasteboardNameDrag] changeCount];
            }
        }

        bool _apple_pasteboard_read(const char *name, drop_content_t *out)
        {
            @autoreleasepool
            {
                _drop_content_clear(out);
                NSPasteboard *pasteboard = _pasteboard(name);
                NSString *desired = [pasteboard availableTypeFromArray:@[ _FILENAMES_TYPE, NSPasteboardTypeString ]];
                if (desired == nil || [pasteboard dataForType:desired] == nil)
                {
                    return false; // SDL refuses such a drop, and sends nothing of it
                }
                if ([desired isEqualToString:_FILENAMES_TYPE])
                {
                    id list = [pasteboard propertyListForType:desired];
                    if (![list isKindOfClass:[NSArray class]])
                    {
                        return false;
                    }
                    for (id entry in (NSArray *)list)
                    {
                        if (![entry isKindOfClass:[NSString class]])
                        {
                            continue;
                        }
                        NSURL *url = [NSURL fileURLWithPath:(NSString *)entry];
                        NSNumber *alias = nil;
                        [url getResourceValue:&alias forKey:NSURLIsAliasFileKey error:nil];
                        if ([alias boolValue])
                        {
                            NSData *bookmark = [NSURL bookmarkDataWithContentsOfURL:url error:nil];
                            NSURL *resolved = bookmark ? [NSURL URLByResolvingBookmarkData:bookmark
                                                                                   options:NSURLBookmarkResolutionWithoutMounting | NSURLBookmarkResolutionWithoutUI
                                                                             relativeToURL:nil
                                                                       bookmarkDataIsStale:nil
                                                                                     error:nil]
                                                       : nil;
                            if (resolved != nil)
                            {
                                url = resolved;
                            }
                        }
                        const char *path = [[[url path] description] UTF8String];
                        if (path)
                        {
                            _drop_content_file(out, path);
                        }
                    }
                    return out->count != 0;
                }
                NSString *string = [pasteboard stringForType:desired];
                const char *bytes = string ? [[string description] UTF8String] : nullptr;
                if (!bytes || !bytes[0])
                {
                    return false; // an empty string drops nothing
                }
                _drop_content_text(out, bytes, strlen(bytes));
                return true;
            }
        }

        bool _apple_pasteboard_make(char *name, size_t capacity)
        {
            @autoreleasepool
            {
                NSPasteboard *pasteboard = [NSPasteboard pasteboardWithUniqueName];
                const char *given = [[pasteboard name] UTF8String];
                if (!given || strlen(given) + 1 > capacity)
                {
                    [pasteboard releaseGlobally];
                    return false;
                }
                memcpy(name, given, strlen(given) + 1);
                [pasteboard clearContents];
                return true;
            }
        }

        void _apple_pasteboard_put_files(const char *name, const char *const *paths, uint32_t count)
        {
            @autoreleasepool
            {
                NSMutableArray<NSURL *> *urls = [NSMutableArray arrayWithCapacity:count];
                for (uint32_t index = 0; index < count; index++)
                {
                    [urls addObject:[NSURL fileURLWithPath:[NSString stringWithUTF8String:paths[index]]]];
                }
                NSPasteboard *pasteboard = _pasteboard(name);
                [pasteboard clearContents];
                [pasteboard writeObjects:urls]; // as a file manager writes them: the file names come with it
            }
        }

        void _apple_pasteboard_put_text(const char *name, const char *text)
        {
            @autoreleasepool
            {
                NSPasteboard *pasteboard = _pasteboard(name);
                [pasteboard clearContents];
                [pasteboard setString:[NSString stringWithUTF8String:text] forType:NSPasteboardTypeString];
            }
        }

        void _apple_pasteboard_put_both(const char *name, const char *path, const char *text)
        {
            @autoreleasepool
            {
                NSPasteboardItem *item = [[NSPasteboardItem alloc] init];
                [item setString:[[NSURL fileURLWithPath:[NSString stringWithUTF8String:path]] absoluteString] forType:NSPasteboardTypeFileURL];
                [item setString:[NSString stringWithUTF8String:text] forType:NSPasteboardTypeString];
                NSPasteboard *pasteboard = _pasteboard(name);
                [pasteboard clearContents];
                [pasteboard writeObjects:@[ item ]];
            }
        }

        void _apple_pasteboard_release(const char *name)
        {
            @autoreleasepool
            {
                [_pasteboard(name) releaseGlobally];
            }
        }

        // ---- the application's icon -------------------------------------------
        // Every size is one bitmap of one NSImage, and AppKit keeps of it one picture of its own,
        // drawn from the bitmap that suits at the image's size in points times the screen's scale
        // (read back: a 32-point image of six bitmaps is one 64-pixel picture). So the image is
        // 128 points, the size of AppKit's own default icon and of the Dock's largest tile - a
        // 256-pixel picture on a 2x display - and not the 1x image's 32, which is what SDL's call
        // would make it: a Dock icon of 64 pixels. A bitmap with alpha is premultiplied in
        // AppKit, and pyco base's pixels are straight and sRGB.
        static constexpr float64_t APPLE_ICON_POINTS = 128.0;

        static NSBitmapImageRep *_icon_bitmap(uint32_t width, uint32_t height)
        {
            return [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:nullptr
                                                           pixelsWide:(NSInteger)width
                                                           pixelsHigh:(NSInteger)height
                                                        bitsPerSample:8
                                                      samplesPerPixel:4
                                                             hasAlpha:YES
                                                             isPlanar:NO
                                                       colorSpaceName:NSDeviceRGBColorSpace
                                                          bytesPerRow:(NSInteger)width * 4
                                                         bitsPerPixel:32];
        }

        // One image as the bitmap AppKit is handed: premultiplied, and tagged sRGB - what pyco base's
        // pixels are (image_t), and what AppKit's kept picture does not say it was handed (read: its
        // color space unnamed and the same, tagged or not), so a case asks it of this.
        static NSBitmapImageRep *_icon_bitmap_of(const image_t &image)
        {
            NSBitmapImageRep *bitmap = _icon_bitmap(image.width, image.height);
            if (!bitmap)
            {
                return nil;
            }
            uint8_t *pixels = [bitmap bitmapData];
            size_t count = (size_t)image.width * image.height;
            for (size_t pixel_index = 0; pixel_index < count; pixel_index++)
            {
                const uint8_t *source = image.pixels + pixel_index * 4;
                uint8_t *destination = pixels + pixel_index * 4;
                uint32_t alpha = source[3];
                for (uint32_t channel = 0; channel < 3; channel++)
                {
                    destination[channel] = (uint8_t)(((uint32_t)source[channel] * alpha + 127) / 255);
                }
                destination[3] = (uint8_t)alpha;
            }
            return [bitmap bitmapImageRepByRetaggingWithColorSpace:[NSColorSpace sRGBColorSpace]];
        }

        bool _apple_icon_bitmap_srgb(const image_t &image)
        {
            @autoreleasepool
            {
                NSBitmapImageRep *bitmap = _icon_bitmap_of(image);
                return bitmap && [bitmap.colorSpace isEqual:[NSColorSpace sRGBColorSpace]];
            }
        }

        bool _apple_set_application_icon(const image_t *images, uint32_t count)
        {
            @autoreleasepool
            {
                if (!count)
                {
                    [NSApp setApplicationIconImage:nil];
                    return true;
                }
                NSImage *icon = [[NSImage alloc] initWithSize:NSMakeSize(APPLE_ICON_POINTS, APPLE_ICON_POINTS)];
                for (uint32_t image_index = 0; image_index < count; image_index++)
                {
                    NSBitmapImageRep *bitmap = _icon_bitmap_of(images[image_index]);
                    if (!bitmap)
                    {
                        set_error("application::set_icon: AppKit made no %u x %u bitmap", images[image_index].width, images[image_index].height);
                        return false;
                    }
                    [icon addRepresentation:bitmap];
                }
                [NSApp setApplicationIconImage:icon];
                return true;
            }
        }

        bool _apple_application_icon_read(allocator_t *allocator, image_t *out, float32_t *points)
        {
            @autoreleasepool
            {
                *out = {};
                *points = 0.0f;
                NSImage *icon = [NSApp applicationIconImage];
                uint32_t pixels = icon.representations.count ? (uint32_t)icon.representations.firstObject.pixelsWide : 0; // the picture AppKit keeps
                NSBitmapImageRep *bitmap = pixels ? _icon_bitmap(pixels, pixels) : nil;
                if (!bitmap)
                {
                    return false;
                }
                memset([bitmap bitmapData], 0, (size_t)pixels * pixels * 4);
                NSGraphicsContext *context = [NSGraphicsContext graphicsContextWithBitmapImageRep:bitmap];
                [NSGraphicsContext saveGraphicsState];
                [NSGraphicsContext setCurrentContext:context];
                context.imageInterpolation = NSImageInterpolationHigh;
                [icon drawInRect:NSMakeRect(0, 0, pixels, pixels) fromRect:NSZeroRect operation:NSCompositingOperationCopy fraction:1.0];
                [NSGraphicsContext restoreGraphicsState];
                *points = (float32_t)icon.size.width;
                *out = {pixels, pixels, (uint8_t *)allocate(allocator, (size_t)pixels * pixels * 4), allocator};
                const uint8_t *drawn = [bitmap bitmapData];
                for (size_t pixel_index = 0; pixel_index < (size_t)pixels * pixels; pixel_index++)
                {
                    const uint8_t *source = drawn + pixel_index * 4;
                    uint8_t *destination = out->pixels + pixel_index * 4;
                    uint32_t alpha = source[3];
                    for (uint32_t channel = 0; channel < 3; channel++)
                    {
                        destination[channel] = alpha ? (uint8_t)minimum(255u, ((uint32_t)source[channel] * 255 + alpha / 2) / alpha) : 0;
                    }
                    destination[3] = (uint8_t)alpha;
                }
                return true;
            }
        }

        // ---- the close key ----

        static const char _close_key_kept = 0; // on a Close item, while the app answers the close key: its own key equivalent and mask

        // Every item of `menu` and its submenus whose action is the key window's close - SDL's
        // Window > Close (SDL_cocoaevents.m, CreateApplicationMenus), or a bundle's own - found by
        // its action and never by its title or its place.
        static void _close_items_settle(NSMenu *menu, bool app_answers)
        {
            for (NSMenuItem *item in [menu itemArray])
            {
                if ([item hasSubmenu])
                {
                    _close_items_settle([item submenu], app_answers);
                }
                if ([item action] != @selector(performClose:))
                {
                    continue;
                }
                NSArray *kept = objc_getAssociatedObject(item, &_close_key_kept);
                // Given up whenever it holds a key, a key that came back while given up included; `kept`
                // is then the last one taken.
                if (app_answers && [[item keyEquivalent] length] > 0)
                {
                    objc_setAssociatedObject(item, &_close_key_kept, @[ [item keyEquivalent], @([item keyEquivalentModifierMask]) ], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                    [item setKeyEquivalent:@""];
                }
                else if (!app_answers && kept)
                {
                    // only what was taken is given back: an SDL whose Close says another key keeps its own
                    [item setKeyEquivalent:kept[0]];
                    [item setKeyEquivalentModifierMask:(NSEventModifierFlags)[kept[1] unsignedIntegerValue]];
                    objc_setAssociatedObject(item, &_close_key_kept, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                }
            }
        }

        void _apple_close_key_answered(bool app_answers)
        {
            @autoreleasepool
            {
                NSMenu *bar = NSApp ? [NSApp mainMenu] : nil;
                if (bar)
                {
                    _close_items_settle(bar, app_answers); // a bar with no Close has nothing to give up: a miss, not an error
                }
            }
        }

        static NSEventModifierFlags _menu_modifiers(uint32_t modifiers)
        {
            return (modifiers & MODIFIER_SHIFT ? NSEventModifierFlagShift : 0) | (modifiers & MODIFIER_CONTROL ? NSEventModifierFlagControl : 0) | (modifiers & MODIFIER_ALT ? NSEventModifierFlagOption : 0) |
                   (modifiers & MODIFIER_SUPER ? NSEventModifierFlagCommand : 0);
        }

        static uint32_t _menu_items_for_key(NSMenu *menu, NSString *key, NSEventModifierFlags modifiers)
        {
            uint32_t count = 0;
            for (NSMenuItem *item in [menu itemArray])
            {
                // Exactly the key and exactly the modifiers: AppKit reads an upper-case "W" as
                // Shift+Command+W, and Option or Control beside Command is another chord.
                NSEventModifierFlags held = [item keyEquivalentModifierMask] & NSEventModifierFlagDeviceIndependentFlagsMask;
                count += [[item keyEquivalent] isEqualToString:key] && held == modifiers ? 1 : 0;
                if ([item hasSubmenu])
                {
                    count += _menu_items_for_key([item submenu], key, modifiers);
                }
            }
            return count;
        }

        uint32_t _apple_menu_items_for_key(const char *key, uint32_t modifiers)
        {
            @autoreleasepool
            {
                NSMenu *bar = NSApp ? [NSApp mainMenu] : nil;
                return bar ? _menu_items_for_key(bar, [NSString stringWithUTF8String:key], _menu_modifiers(modifiers)) : 0;
            }
        }

        static void _close_items_hold(NSMenu *menu, NSString *key, NSEventModifierFlags modifiers)
        {
            for (NSMenuItem *item in [menu itemArray])
            {
                if ([item hasSubmenu])
                {
                    _close_items_hold([item submenu], key, modifiers);
                }
                if ([item action] == @selector(performClose:))
                {
                    [item setKeyEquivalent:key];
                    [item setKeyEquivalentModifierMask:modifiers];
                }
            }
        }

        void _apple_close_key_set(const char *key, uint32_t modifiers)
        {
            @autoreleasepool
            {
                NSMenu *bar = NSApp ? [NSApp mainMenu] : nil;
                if (bar)
                {
                    _close_items_hold(bar, [NSString stringWithUTF8String:key], _menu_modifiers(modifiers));
                }
            }
        }

        static uint32_t _close_items_in(NSMenu *menu)
        {
            uint32_t count = 0;
            for (NSMenuItem *item in [menu itemArray])
            {
                count += [item action] == @selector(performClose:) ? 1 : 0;
                if ([item hasSubmenu])
                {
                    count += _close_items_in([item submenu]);
                }
            }
            return count;
        }

        uint32_t _apple_close_items()
        {
            @autoreleasepool
            {
                NSMenu *bar = NSApp ? [NSApp mainMenu] : nil;
                return bar ? _close_items_in(bar) : 0;
            }
        }

        bool _apple_menu_takes_command_key(const char *key, uint16_t key_code, bool *asked)
        {
            @autoreleasepool
            {
                NSMenu *bar = NSApp ? [NSApp mainMenu] : nil;
                *asked = bar && [NSApp keyWindow] == nil;
                if (!*asked)
                {
                    return false;
                }
                NSString *characters = [NSString stringWithUTF8String:key];
                NSEvent *press = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:NSEventModifierFlagCommand timestamp:0 windowNumber:0 context:nil characters:characters charactersIgnoringModifiers:characters isARepeat:NO keyCode:key_code];
                return [bar performKeyEquivalent:press];
            }
        }

        // ---- the menu bar ----

        // The bar's state, the process's as AppKit's bar is: SDL's own, kept from the first bar of the app's to be
        // given back as it was; the target every item of the app's sends to; and the items made, by tag - the entry's
        // place in the table - so a state, a key equivalent or a case finds its item where it stands.
        static NSMenu *_sdl_bar = nil;
        static NSMenu *_sdl_windows = nil;
        static NSMenu *_sdl_services = nil;
        static NSMenu *_app_bar = nil;
        static NSMutableArray<NSMenuItem *> *_menu_items = nil;
        static const list_t<_menu_entry_t> *_menu_table = nullptr; // the application's table: what an item's state is read from

        // The app's window that is key, by SDL's id: 0 where none is - a panel of the system's in front, or no window.
        static SDL_WindowID _menu_key_window()
        {
            NSWindow *key = [NSApp keyWindow];
            SDL_WindowID found = 0;
            int count = 0;
            SDL_Window **windows = key ? SDL_GetWindows(&count) : nullptr;
            for (int index = 0; windows && index < count; index++)
            {
                if ((__bridge NSWindow *)SDL_GetPointerProperty(SDL_GetWindowProperties(windows[index]), SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr) == key)
                {
                    found = SDL_GetWindowID(windows[index]);
                }
            }
            SDL_free(windows);
            return found;
        }

        // **Edit's roles where the key window is the system's**: a file panel, a sheet, the color or
        // font panel has fields of its own that copy and paste as every app's do - through the responder chain, by the
        // standard actions - so there the role is the standard item: validated by the chain's target and sent to it.
        // The app's own window key, or none at all, and the role is the app's ui's.
        static SEL _menu_role_action(menu_role_t role)
        {
            switch (role)
            {
            case menu_role_t::undo:
                return @selector(undo:);
            case menu_role_t::redo:
                return @selector(redo:);
            case menu_role_t::cut:
                return @selector(cut:);
            case menu_role_t::copy:
                return @selector(copy:);
            case menu_role_t::paste:
                return @selector(paste:);
            case menu_role_t::select_all:
                return @selector(selectAll:);
            case menu_role_t::none:
            case menu_role_t::about:
            case menu_role_t::settings:
            case menu_role_t::quit:
            case menu_role_t::window:
            case menu_role_t::help:
                return nil;
            }
            return nil;
        }

        static bool _menu_role_to_chain(menu_role_t role, SDL_WindowID app_key, bool any_key) { return _menu_role_action(role) && !app_key && any_key; }

        // The chain's answer for `action`: its target - `target`, else whatever the chain finds - asked as it asks the
        // standard item (an item of that action, since the target reads the action off what it validates), or sent the
        // action. False where nothing in the chain takes it.
        static bool _menu_chain_answer(NSMenuItem *item, SEL action, ::id target, bool perform)
        {
            ::id taker = target ? target : [NSApp targetForAction:action to:nil from:item];
            if (!taker)
            {
                return false;
            }
            if (perform)
            {
                return [NSApp sendAction:action to:taker from:item];
            }
            NSMenuItem *standard = [[NSMenuItem alloc] initWithTitle:[item title] action:action keyEquivalent:@""];
            if ([taker respondsToSelector:@selector(validateMenuItem:)])
            {
                return [(id<NSMenuItemValidation>)taker validateMenuItem:standard];
            }
            if ([taker respondsToSelector:@selector(validateUserInterfaceItem:)])
            {
                return [(id<NSUserInterfaceValidations>)taker validateUserInterfaceItem:standard];
            }
            return true; // it answers the action and asks nothing of it
        }

    } // namespace application
} // namespace pyco

// Every item of the app's sends here: its choice told as an SDL event, in its place among SDL's own, and its state
// read from the table when AppKit asks - as a menu opens, and before a key equivalent is performed.
@interface PycoMenuTarget : NSObject <NSMenuItemValidation>
- (void)chosen:(NSMenuItem *)item;
@end

@implementation PycoMenuTarget
- (void)chosen:(NSMenuItem *)item
{
    using namespace pyco::application;
    NSInteger tag = [item tag];
    if (!state.menu_event || !_menu_table || tag < 0 || (uint32_t)tag >= _menu_table->length)
    {
        return;
    }
    const _menu_entry_t &entry = _menu_table->data[tag];
    if (_menu_role_to_chain(entry.role, _menu_key_window(), [NSApp keyWindow] != nil))
    {
        _menu_chain_answer(item, _menu_role_action(entry.role), nil, true); // the system's window: its own field copies
        return;
    }
    SDL_Event event = {};
    event.type = state.menu_event;
    event.user.code = (Sint32)entry.role;
    event.user.data1 = (void *)(uintptr_t)(entry.id & 0xffffffffu); // the id in two halves: a pointer is not 64 bits everywhere
    event.user.data2 = (void *)(uintptr_t)(entry.id >> 32);
    event.user.windowID = _menu_key_window(); // the app's window that was key; none where a panel of the system's is
    SDL_PushEvent(&event);
}

- (BOOL)validateMenuItem:(NSMenuItem *)item
{
    using namespace pyco::application;
    NSInteger tag = [item tag];
    if (!_menu_table || tag < 0 || (uint32_t)tag >= _menu_table->length || _menu_table->data[tag].disabled)
    {
        return NO;
    }
    // Edit's roles are the ui's to answer too: enabled where the key window's focused item takes
    // the role's chord - and the responder chain's where the key window is the system's
    menu_role_t role = _menu_table->data[tag].role;
    SDL_WindowID key = _menu_key_window();
    if (_menu_role_to_chain(role, key, [NSApp keyWindow] != nil))
    {
        return _menu_chain_answer(item, _menu_role_action(role), nil, false);
    }
    return _menu_role_enabled(role, key ? _window_from_sdl_id(key) : window_t{});
}
@end

namespace pyco
{
    namespace application
    {
        static PycoMenuTarget *_menu_target = nil;

        // ---- the layout's Command layer -----------------------------------------------
        // A key's virtual key code, for the keys a layout types a character on: SDL's own table is its internals', so
        // this is the platform's (Carbon's kVK_ANSI_*), by position. 0xffff for a key that types none.
        static uint16_t _virtual_key(key_t key)
        {
            switch (key)
            {
            case key_t::a:
                return kVK_ANSI_A;
            case key_t::b:
                return kVK_ANSI_B;
            case key_t::c:
                return kVK_ANSI_C;
            case key_t::d:
                return kVK_ANSI_D;
            case key_t::e:
                return kVK_ANSI_E;
            case key_t::f:
                return kVK_ANSI_F;
            case key_t::g:
                return kVK_ANSI_G;
            case key_t::h:
                return kVK_ANSI_H;
            case key_t::i:
                return kVK_ANSI_I;
            case key_t::j:
                return kVK_ANSI_J;
            case key_t::k:
                return kVK_ANSI_K;
            case key_t::l:
                return kVK_ANSI_L;
            case key_t::m:
                return kVK_ANSI_M;
            case key_t::n:
                return kVK_ANSI_N;
            case key_t::o:
                return kVK_ANSI_O;
            case key_t::p:
                return kVK_ANSI_P;
            case key_t::q:
                return kVK_ANSI_Q;
            case key_t::r:
                return kVK_ANSI_R;
            case key_t::s:
                return kVK_ANSI_S;
            case key_t::t:
                return kVK_ANSI_T;
            case key_t::u:
                return kVK_ANSI_U;
            case key_t::v:
                return kVK_ANSI_V;
            case key_t::w:
                return kVK_ANSI_W;
            case key_t::x:
                return kVK_ANSI_X;
            case key_t::y:
                return kVK_ANSI_Y;
            case key_t::z:
                return kVK_ANSI_Z;
            case key_t::digit_1:
                return kVK_ANSI_1;
            case key_t::digit_2:
                return kVK_ANSI_2;
            case key_t::digit_3:
                return kVK_ANSI_3;
            case key_t::digit_4:
                return kVK_ANSI_4;
            case key_t::digit_5:
                return kVK_ANSI_5;
            case key_t::digit_6:
                return kVK_ANSI_6;
            case key_t::digit_7:
                return kVK_ANSI_7;
            case key_t::digit_8:
                return kVK_ANSI_8;
            case key_t::digit_9:
                return kVK_ANSI_9;
            case key_t::digit_0:
                return kVK_ANSI_0;
            case key_t::minus:
                return kVK_ANSI_Minus;
            case key_t::equals:
                return kVK_ANSI_Equal;
            case key_t::left_bracket:
                return kVK_ANSI_LeftBracket;
            case key_t::right_bracket:
                return kVK_ANSI_RightBracket;
            case key_t::backslash:
                return kVK_ANSI_Backslash;
            case key_t::semicolon:
                return kVK_ANSI_Semicolon;
            case key_t::apostrophe:
                return kVK_ANSI_Quote;
            case key_t::grave:
                return kVK_ANSI_Grave;
            case key_t::comma:
                return kVK_ANSI_Comma;
            case key_t::period:
                return kVK_ANSI_Period;
            case key_t::slash:
                return kVK_ANSI_Slash;
            default:
                return 0xffff;
            }
        }

        // The current layout's input source, kept: read at the first chord and again only after SDL says the keymap
        // changed (`_apple_keymap_changed`), which it says before the press it belongs to.
        static TISInputSourceRef _current_layout = nullptr;
        static const char *_layout_forced = nullptr; // a case's: the layout every "current" read answers instead

        void _apple_layout_force(const char *layout)
        {
            _layout_forced = layout;
            _apple_keymap_changed();
        }

        void _apple_keymap_changed()
        {
            if (_current_layout)
            {
                CFRelease(_current_layout);
                _current_layout = nullptr;
            }
        }

        // The input source of `layout` (an id; null for the current one), retained for the caller to release; null where
        // there is none installed by that id.
        static TISInputSourceRef _layout_source(const char *layout)
        {
            layout = layout ? layout : _layout_forced;
            if (!layout)
            {
                if (!_current_layout)
                {
                    _current_layout = TISCopyCurrentKeyboardLayoutInputSource();
                }
                if (_current_layout)
                {
                    CFRetain(_current_layout);
                }
                return _current_layout;
            }
            NSString *wanted = [NSString stringWithUTF8String:layout];
            NSDictionary *filter = @{(__bridge NSString *)kTISPropertyInputSourceID : wanted};
            CFArrayRef sources = TISCreateInputSourceList((__bridge CFDictionaryRef)filter, true);
            TISInputSourceRef source = nullptr;
            if (sources && CFArrayGetCount(sources) > 0)
            {
                source = (TISInputSourceRef)CFArrayGetValueAtIndex(sources, 0);
                CFRetain(source);
            }
            if (sources)
            {
                CFRelease(sources);
            }
            return source;
        }

        bool _apple_layout_id(bool machine, char *buffer, size_t size)
        {
            @autoreleasepool
            {
                TISInputSourceRef source = machine ? TISCopyCurrentKeyboardLayoutInputSource() : _layout_source(nullptr);
                CFStringRef identifier = source ? (CFStringRef)TISGetInputSourceProperty(source, kTISPropertyInputSourceID) : nullptr;
                bool known = identifier && CFStringGetCString(identifier, buffer, (CFIndex)size, kCFStringEncodingUTF8);
                if (source)
                {
                    CFRelease(source);
                }
                if (!known && size)
                {
                    buffer[0] = 0;
                }
                return known;
            }
        }

        // What the key `code` types in `source`'s table with `modifier_state` (UCKeyTranslate's, shifted down by 8): its
        // first UTF-16 unit, 0 for none; false where the source has no table.
        static bool _layout_types(TISInputSourceRef source, uint16_t code, UInt32 modifier_state, UniChar *typed, UniCharCount *length)
        {
            CFDataRef data = source ? (CFDataRef)TISGetInputSourceProperty(source, kTISPropertyUnicodeKeyLayoutData) : nullptr;
            *length = 0;
            if (!data)
            {
                return false;
            }
            UInt32 dead = 0;
            OSStatus status = UCKeyTranslate((const UCKeyboardLayout *)CFDataGetBytePtr(data), code, kUCKeyActionDown, modifier_state, LMGetKbdType(), kUCKeyTranslateNoDeadKeysBit, &dead, 4, length, typed);
            if (status != noErr)
            {
                *length = 0;
            }
            return true;
        }

        uint32_t _apple_command_character(key_t key, const char *layout, bool *read)
        {
            @autoreleasepool
            {
                uint16_t code = _virtual_key(key);
                if (code == 0xffff)
                {
                    *read = true; // a key that types no character on any layout: an arrow, a function key
                    return 0;
                }
                if (key == key_t::grave && KBGetLayoutType(LMGetKbdType()) == kKeyboardISO)
                {
                    code = kVK_ISO_Section; // UCKeyTranslate swaps these two on an ISO keyboard, which SDL's keymap undoes the same way (thirdparty/SDL3-3.4.20/src/video/cocoa/SDL_cocoakeyboard.m:354): a version that drops its swap drops this one
                }
                TISInputSourceRef source = _layout_source(layout);
                UniChar typed[4] = {};
                UniCharCount length = 0;
                *read = _layout_types(source, code, (cmdKey >> 8) & 0xFF, typed, &length); // the Command layer: what the menu bar matches
                if (source)
                {
                    CFRelease(source);
                }
                return length == 0 || typed[0] < 0x20 || typed[0] == 0x7f ? 0 : typed[0];
            }
        }

        // **A key equivalent**: a letter's chord is its letter, which AppKit matches on whichever key the
        // layout's Command layer types it with, as the ui does; a digit's or a punctuation key's is what that layer types
        // at the key's position, so AppKit matches it there, as the ui does too - AZERTY's 1 key is "&". Unshifted -
        // Shift is in the mask, and an upper-case character would be Shift+ to AppKit - or AppKit's own for a
        // key that is no character. Empty for a key with neither.
        static NSString *_menu_key_equivalent(key_t key)
        {
            if (key == key_t::none)
            {
                return @"";
            }
            SDL_Scancode scancode = (SDL_Scancode)key;
            unichar function = 0;
            switch (scancode)
            {
            case SDL_SCANCODE_UP:
                function = NSUpArrowFunctionKey;
                break;
            case SDL_SCANCODE_DOWN:
                function = NSDownArrowFunctionKey;
                break;
            case SDL_SCANCODE_LEFT:
                function = NSLeftArrowFunctionKey;
                break;
            case SDL_SCANCODE_RIGHT:
                function = NSRightArrowFunctionKey;
                break;
            case SDL_SCANCODE_HOME:
                function = NSHomeFunctionKey;
                break;
            case SDL_SCANCODE_END:
                function = NSEndFunctionKey;
                break;
            case SDL_SCANCODE_PAGEUP:
                function = NSPageUpFunctionKey;
                break;
            case SDL_SCANCODE_PAGEDOWN:
                function = NSPageDownFunctionKey;
                break;
            case SDL_SCANCODE_DELETE:
                function = NSDeleteFunctionKey;
                break;
            case SDL_SCANCODE_RETURN:
                function = '\r';
                break;
            case SDL_SCANCODE_TAB:
                function = '\t';
                break;
            case SDL_SCANCODE_ESCAPE:
                function = 0x1b;
                break;
            case SDL_SCANCODE_BACKSPACE:
                function = NSBackspaceCharacter;
                break;
            default:
                break;
            }
            if (scancode >= SDL_SCANCODE_F1 && scancode <= SDL_SCANCODE_F12)
            {
                function = (unichar)(NSF1FunctionKey + (scancode - SDL_SCANCODE_F1));
            }
            if (function)
            {
                return [NSString stringWithCharacters:&function length:1];
            }
            if (key >= key_t::a && key <= key_t::z)
            {
                unichar letter = (unichar)('a' + ((uint32_t)key - (uint32_t)key_t::a));
                return [NSString stringWithCharacters:&letter length:1];
            }
            bool read = false;
            unichar character = (unichar)_apple_command_character(key, nullptr, &read);
            if (!character)
            {
                return @"";
            }
            return [NSString stringWithCharacters:&character length:1];
        }

        static NSEventModifierFlags _menu_mask(uint32_t modifiers)
        {
            return (modifiers & MODIFIER_SHIFT ? NSEventModifierFlagShift : 0) | (modifiers & MODIFIER_CONTROL ? NSEventModifierFlagControl : 0) | (modifiers & MODIFIER_ALT ? NSEventModifierFlagOption : 0) |
                   (modifiers & MODIFIER_SUPER ? NSEventModifierFlagCommand : 0);
        }

        // An item of the platform's own: its chord appended to the table, so the bar holds it from the app as it
        // holds the app's own, and its tag that entry's place.
        static NSMenuItem *_menu_system_item(NSMenu *menu, list_t<_menu_entry_t> *entries, NSString *title, SEL action, key_t key, uint32_t modifiers)
        {
            NSMenuItem *item = [menu addItemWithTitle:title action:action keyEquivalent:_menu_key_equivalent(key)];
            [item setKeyEquivalentModifierMask:_menu_mask(modifiers)];
            [item setTag:(NSInteger)entries->length];
            _menu_entry_t entry = {};
            entry.key = key;
            entry.modifiers = modifiers;
            PYCO_ASSERT(entries->length < entries->capacity); // its room reserved with the app's (MENU_PLATFORM_ITEMS): no allocation here
            list_push(entries, entry);
            [_menu_items addObject:item];
            return item;
        }

        // An item of the app's, made where `menu` is; and its submenu's, after it - the table's own walk. The roles
        // the app menu takes - About, Settings..., Quit - are handed back to be placed there, keeping their tag.
        static void _menu_items_make(NSMenu *menu, const menu_item_t *items, uint32_t count, uint32_t *at, NSMenuItem **about, NSMenuItem **settings, NSMenuItem **quit)
        {
            for (uint32_t index = 0; items && index < count; index++)
            {
                const menu_item_t &described = items[index];
                uint32_t tag = (*at)++;
                if (described.separator)
                {
                    [menu addItem:[NSMenuItem separatorItem]]; // its place in `_menu_items` stays the placeholder
                    continue;
                }
                NSString *title = [NSString stringWithUTF8String:described.label ? described.label : ""];
                bool quits = described.role == menu_role_t::quit;
                NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:title ? title : @"" action:quits ? @selector(terminate:) : @selector(chosen:) keyEquivalent:_menu_key_equivalent(described.key)];
                [item setKeyEquivalentModifierMask:_menu_mask(described.modifiers)];
                [item setTag:(NSInteger)tag];
                [item setTarget:quits ? nil : _menu_target]; // Quit is the application's terminate:, which SDL makes its quit
                [item setState:described.checked ? NSControlStateValueOn : NSControlStateValueOff];
                _menu_items[tag] = item;
                switch (described.role)
                {
                case menu_role_t::about:
                    *about = item;
                    break;
                case menu_role_t::settings:
                    *settings = item;
                    break;
                case menu_role_t::quit:
                    *quit = item;
                    break;
                case menu_role_t::none:
                case menu_role_t::undo:
                case menu_role_t::redo:
                case menu_role_t::cut:
                case menu_role_t::copy:
                case menu_role_t::paste:
                case menu_role_t::select_all:
                case menu_role_t::window:
                case menu_role_t::help:
                    [menu addItem:item];
                    break;
                }
                if (described.items && described.item_count)
                {
                    NSMenu *submenu = [[NSMenu alloc] initWithTitle:title ? title : @""];
                    [item setSubmenu:submenu];
                    _menu_items_make(submenu, described.items, described.item_count, at, about, settings, quit);
                }
            }
        }

        // The application's name, as the system's items say it: the bundle's, else the process's.
        static NSString *_menu_application_name()
        {
            NSDictionary *info = [[NSBundle mainBundle] infoDictionary];
            NSString *name = info[@"CFBundleDisplayName"];
            name = [name length] ? name : info[@"CFBundleName"];
            return [name length] ? name : [[NSProcessInfo processInfo] processName];
        }

        void _apple_menu_bar_build(const menu_bar_t &bar, list_t<_menu_entry_t> *entries)
        {
            @autoreleasepool
            {
                if (!NSApp)
                {
                    return;
                }
                if (!_sdl_bar)
                {
                    _sdl_bar = [NSApp mainMenu]; // SDL's, as it made it, given back by a bar of no menus and at shutdown
                    _sdl_windows = [NSApp windowsMenu];
                    _sdl_services = [NSApp servicesMenu];
                }
                if (!_menu_target)
                {
                    _menu_target = [[PycoMenuTarget alloc] init];
                }
                _menu_table = entries;
                // by tag: the app's items at their entries' places - a placeholder until made, and for a separator -
                // and the platform's own appended after, as their entries are
                _menu_items = [NSMutableArray arrayWithCapacity:entries->length + 16];
                for (uint32_t tag = 0; tag < entries->length; tag++)
                {
                    [_menu_items addObject:[NSMenuItem separatorItem]];
                }
                NSMenu *made = [[NSMenu alloc] initWithTitle:@""];
                NSMenu *app_menu = [[NSMenu alloc] initWithTitle:@""];
                NSMenuItem *app_item = [[NSMenuItem alloc] initWithTitle:@"" action:nil keyEquivalent:@""];
                [app_item setSubmenu:app_menu];
                [made addItem:app_item]; // the first item is the application's menu, whatever it holds
                NSMenuItem *about = nil;
                NSMenuItem *settings = nil;
                NSMenuItem *quit = nil;
                NSMenu *window_menu = nil;
                NSMenu *help_menu = nil;
                uint32_t at = 0;
                for (uint32_t index = 0; bar.menus && index < bar.menu_count; index++)
                {
                    const menu_t &described = bar.menus[index];
                    NSString *title = [NSString stringWithUTF8String:described.title ? described.title : ""];
                    NSMenu *menu = [[NSMenu alloc] initWithTitle:title ? title : @""];
                    if (described.role == menu_role_t::window)
                    {
                        // the system's Window menu: Minimize, Zoom and Full Screen first, the app's own after, the
                        // window list AppKit's; no Close, which is the app's to say
                        _menu_system_item(menu, entries, @"Minimize", @selector(performMiniaturize:), key_t::m, MODIFIER_SUPER);
                        _menu_system_item(menu, entries, @"Zoom", @selector(performZoom:), key_t::none, 0);
                        _menu_system_item(menu, entries, @"Toggle Full Screen", @selector(toggleFullScreen:), key_t::f, MODIFIER_CONTROL | MODIFIER_SUPER);
                        window_menu = menu;
                    }
                    help_menu = described.role == menu_role_t::help ? menu : help_menu;
                    // the app's items keep the table's walk, their tags counted on their own: the platform's entries
                    // are appended after every app entry, wherever their items stand
                    _menu_items_make(menu, described.items, described.items ? described.item_count : 0, &at, &about, &settings, &quit);
                    if (window_menu == menu && [menu numberOfItems] > 3)
                    {
                        [menu insertItem:[NSMenuItem separatorItem] atIndex:3];
                    }
                    NSMenuItem *holder = [[NSMenuItem alloc] initWithTitle:title ? title : @"" action:nil keyEquivalent:@""];
                    [holder setSubmenu:menu];
                    [made addItem:holder];
                }
                // the application's menu: About, Settings..., Services, the hides, Quit - the app's own items with
                // those roles in their places, the system's where it gave none
                NSString *name = _menu_application_name();
                if (about)
                {
                    [app_menu addItem:about];
                }
                else
                {
                    _menu_system_item(app_menu, entries, [@"About " stringByAppendingString:name], @selector(orderFrontStandardAboutPanel:), key_t::none, 0);
                }
                if (settings)
                {
                    [app_menu addItem:[NSMenuItem separatorItem]];
                    [app_menu addItem:settings];
                }
                [app_menu addItem:[NSMenuItem separatorItem]];
                NSMenu *services = [[NSMenu alloc] initWithTitle:@""];
                NSMenuItem *services_item = [app_menu addItemWithTitle:@"Services" action:nil keyEquivalent:@""];
                [services_item setSubmenu:services];
                [app_menu addItem:[NSMenuItem separatorItem]];
                _menu_system_item(app_menu, entries, [@"Hide " stringByAppendingString:name], @selector(hide:), key_t::h, MODIFIER_SUPER);
                _menu_system_item(app_menu, entries, @"Hide Others", @selector(hideOtherApplications:), key_t::h, MODIFIER_ALT | MODIFIER_SUPER);
                _menu_system_item(app_menu, entries, @"Show All", @selector(unhideAllApplications:), key_t::none, 0);
                [app_menu addItem:[NSMenuItem separatorItem]];
                if (quit)
                {
                    [app_menu addItem:quit];
                }
                else
                {
                    _menu_system_item(app_menu, entries, [@"Quit " stringByAppendingString:name], @selector(terminate:), key_t::q, MODIFIER_SUPER);
                }
                [NSApp setMainMenu:made];
                [NSApp setServicesMenu:services];
                [NSApp setWindowsMenu:window_menu]; // nil: no Window menu, and no window list
                [NSApp setHelpMenu:help_menu];
                _app_bar = made;
            }
        }

        void _apple_menu_bar_state(const list_t<_menu_entry_t> &entries)
        {
            @autoreleasepool
            {
                _menu_table = &entries;
                for (uint32_t tag = 0; _menu_items && tag < entries.length && tag < [_menu_items count]; tag++)
                {
                    NSMenuItem *item = _menu_items[tag];
                    if (![item isSeparatorItem] && entries.data[tag].id)
                    {
                        [item setState:entries.data[tag].checked ? NSControlStateValueOn : NSControlStateValueOff];
                    }
                }
                [[NSApp mainMenu] update]; // a menu open now shows what is enabled now
            }
        }

        void _apple_menu_bar_keys(const list_t<_menu_entry_t> &entries)
        {
            @autoreleasepool
            {
                for (uint32_t tag = 0; _menu_items && tag < entries.length && tag < [_menu_items count]; tag++)
                {
                    NSMenuItem *item = _menu_items[tag];
                    if (![item isSeparatorItem])
                    {
                        [item setKeyEquivalent:_menu_key_equivalent(entries.data[tag].key)]; // the layout's character for the key now
                    }
                }
            }
        }

        void _apple_menu_bar_restore()
        {
            @autoreleasepool
            {
                if (_sdl_bar)
                {
                    [NSApp setMainMenu:_sdl_bar];
                    [NSApp setWindowsMenu:_sdl_windows];
                    [NSApp setServicesMenu:_sdl_services];
                    [NSApp setHelpMenu:nil];
                }
                _app_bar = nil;
                _menu_items = nil;
                _menu_table = nullptr;
            }
        }

        static NSMenuItem *_menu_item_of(uint64_t id)
        {
            for (uint32_t tag = 0; id && _menu_table && _menu_items && tag < _menu_table->length && tag < [_menu_items count]; tag++)
            {
                if (_menu_table->data[tag].id == id && !_menu_table->data[tag].separator)
                {
                    return _menu_items[tag];
                }
            }
            return nil;
        }

        const void *_apple_menu_item(uint64_t id) { return (__bridge const void *)_menu_item_of(id); }

        bool _apple_menu_item_enabled(uint64_t id)
        {
            NSMenuItem *item = _menu_item_of(id);
            return item && [item target] == _menu_target && [_menu_target validateMenuItem:item];
        }

        bool _apple_menu_item_checked(uint64_t id)
        {
            NSMenuItem *item = _menu_item_of(id);
            return item && [item state] == NSControlStateValueOn;
        }

        bool _apple_menu_choose(uint64_t id)
        {
            @autoreleasepool
            {
                NSMenuItem *item = _menu_item_of(id);
                NSMenu *menu = item ? [item menu] : nil;
                if (!menu)
                {
                    return false;
                }
                [menu performActionForItemAtIndex:[menu indexOfItem:item]]; // as a click on it: its menu sends its action
                return true;
            }
        }

        bool _apple_menu_role_chain(uint64_t id, bool app_window_key, bool window_key, void *responder, bool perform, bool *routed)
        {
            @autoreleasepool
            {
                NSMenuItem *item = _menu_item_of(id);
                menu_role_t role = item ? _menu_table->data[[item tag]].role : menu_role_t::none;
                *routed = item && _menu_role_to_chain(role, app_window_key ? 1 : 0, window_key);
                return *routed && _menu_chain_answer(item, _menu_role_action(role), (__bridge ::id)responder, perform);
            }
        }

        bool _apple_menu_bar_is_app(bool *window_menu, bool *help_menu)
        {
            NSMenu *bar = NSApp ? [NSApp mainMenu] : nil;
            *window_menu = _app_bar && [NSApp windowsMenu] && [[NSApp windowsMenu] supermenu] == _app_bar;
            *help_menu = _app_bar && [NSApp helpMenu] && [[NSApp helpMenu] supermenu] == _app_bar;
            return bar && bar == _app_bar;
        }

        bool _apple_menu_press(uint16_t key_code, uint32_t modifiers, const char *layout, bool *asked)
        {
            @autoreleasepool
            {
                NSMenu *bar = NSApp ? [NSApp mainMenu] : nil;
                *asked = bar && [NSApp keyWindow] == nil;
                if (!*asked)
                {
                    return false;
                }
                // the characters `layout` gives the key with Command held, as a real press of it carries them - a named
                // layout, so a case never reads the machine's own
                TISInputSourceRef source = _layout_source(layout);
                UniChar typed[4] = {};
                UniCharCount length = 0;
                _layout_types(source, key_code, (cmdKey >> 8) & 0xFF, typed, &length);
                if (source)
                {
                    CFRelease(source);
                }
                NSString *characters = [NSString stringWithCharacters:typed length:length];
                NSEvent *press = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                                  location:NSZeroPoint
                                             modifierFlags:_menu_mask(modifiers)
                                                 timestamp:0
                                              windowNumber:0
                                                   context:nil
                                                characters:characters
                               charactersIgnoringModifiers:characters
                                                 isARepeat:NO
                                                   keyCode:key_code];
                return [bar performKeyEquivalent:press];
            }
        }

    } // namespace application
} // namespace pyco

// ---- the file manager and the Trash: the two doors AppKit and Foundation answer -----------------------------------
// Each is handed a path its caller has already checked (filesystem::_system_path_checked): absolute, below MAXIMUM_PATH,
// there, its trailing separators off. The path becomes a file URL with `isDirectory:NO`, which asks nothing of the disk:
// a link is named as itself, never with the separator a folder's URL would gain from what it leads to. The error words
// name the system's domain and code, never the path, whose bytes are a stranger's.
namespace pyco
{
    namespace application
    {
        bool _apple_reveal_in_file_manager(const char *path)
        {
            @autoreleasepool
            {
                NSString *spelled = [[NSFileManager defaultManager] stringWithFileSystemRepresentation:path length:strlen(path)];
                if (!spelled)
                {
                    set_error("application::reveal_in_file_manager: the path could not be spelled as the system's");
                    return false;
                }
                // A folder is selected in its parent as a file is: the Finder's own "Reveal in Finder", never the
                // folder opened.
                NSURL *url = [NSURL fileURLWithPath:spelled isDirectory:NO];
                [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:@[ url ]];
                return true;
            }
        }
    } // namespace application

    namespace filesystem
    {
        bool _apple_move_to_trash(const char *path, trash_cause_t *cause)
        {
            @autoreleasepool
            {
                // NSFileManager's shared instance is the main thread's: a job makes its own.
                NSFileManager *manager = [NSThread isMainThread] ? [NSFileManager defaultManager] : [[NSFileManager alloc] init];
                NSString *spelled = [manager stringWithFileSystemRepresentation:path length:strlen(path)];
                if (!spelled)
                {
                    set_error("filesystem::move_to_trash: the path could not be spelled as the system's");
                    *cause = trash_cause_t::other;
                    return false;
                }
                NSURL *url = [NSURL fileURLWithPath:spelled isDirectory:NO];
                NSError *error = nil;
                if ([manager trashItemAtURL:url resultingItemURL:nil error:&error])
                {
                    return true;
                }
                NSInteger code = error ? error.code : 0;
                bool cocoa = error && [error.domain isEqualToString:NSCocoaErrorDomain];
                bool posix = error && [error.domain isEqualToString:NSPOSIXErrorDomain];
                // A volume with no Trash answers that the feature is unsupported: nothing moved, and nothing removed.
                if ((cocoa && code == NSFeatureUnsupportedError) || (posix && code == ENOTSUP))
                {
                    *cause = trash_cause_t::no_trash;
                }
                else if ((cocoa && (code == NSFileNoSuchFileError || code == NSFileReadNoSuchFileError)) || (posix && code == ENOENT))
                {
                    *cause = trash_cause_t::missing;
                }
                else if ((cocoa && (code == NSFileWriteNoPermissionError || code == NSFileReadNoPermissionError || code == NSFileWriteVolumeReadOnlyError)) ||
                         (posix && (code == EACCES || code == EPERM || code == EROFS)))
                {
                    *cause = trash_cause_t::permission;
                }
                else
                {
                    *cause = trash_cause_t::other;
                }
                set_error("filesystem::move_to_trash: the system refused it (%s %ld)", error ? error.domain.UTF8String : "no error", (long)code);
                return false;
            }
        }
    } // namespace filesystem
} // namespace pyco
