// SPDX-License-Identifier: MIT
// Xiaomi 14 (houji) iOS 18.6.2 (22G100) keyboard geometry adaptation.
// Ported from hardware-verified iOS 16 UnifiedKeyboardGeometry.mm (SniperGER/ReScale2):
// adapts portrait keyboard width from donor iPhone15,2 (393pt) to native houji 1200x2670@3x (400x890pt).
#import <Foundation/Foundation.h>
#import <CoreGraphics/CGGeometry.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

struct Insets { CGFloat top, left, bottom, right; };
using SizeMethod = CGSize (*)(id, SEL, NSInteger);
using PaddingMethod = Insets (*)(id, SEL, NSInteger, id);
using WidthMethod = CGFloat (*)(id, SEL);

struct Entry {
    const char *name;
    SEL selector;
    SizeMethod original;
};

Entry gSizeEntries[] = {
    {"defaultSizeForInterfaceOrientation:", nullptr, nullptr},
    {"keyboardSizeForInterfaceOrientation:", nullptr, nullptr},
    {"sizeForInterfaceOrientation:", nullptr, nullptr},
};

PaddingMethod gPaddingOriginal = nullptr;
SEL gPaddingSelector = nullptr;
WidthMethod gTraitsWidthOriginal = nullptr;
SEL gTraitsWidthSelector = nullptr;

unsigned gReportCount = 0;
unsigned gTraitsReportCount = 0;
thread_local bool gInGeometry = false;

void report(NSString *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    NSString *line = [[NSString alloc] initWithFormat:format arguments:arguments];
    va_end(arguments);
    // Geometry-only log (no typed characters or text fields) in world-writable pre-created cache dir.
    const char *path = "/private/var/mobile/Library/Caches/NativeAdrenoMetalV2-air-cache/houji-kb-geom.log";
    const int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW, 0666);
    if (fd < 0) return;
    struct stat st = {};
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size < 16384) {
        NSData *data = [[line stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
        if (data.length < 1024) {
            (void)write(fd, data.bytes, data.length);
        }
    }
    close(fd);
}

bool exactType(Method method, unsigned argument, const char *expected) {
    char *type = (argument == UINT_MAX)
        ? method_copyReturnType(method)
        : method_copyArgumentType(method, argument);
    const bool same = type && !strcmp(type, expected);
    free(type);
    return same;
}

bool queryHoujiMainScreen(CGRect *outBounds, CGRect *outNative, CGFloat *outScale, NSInteger *outIdiom) {
    Class screenClass = NSClassFromString(@"UIScreen");
    Class deviceClass = NSClassFromString(@"UIDevice");
    if (!screenClass || !deviceClass) return false;
    id screen = ((id (*)(id, SEL))objc_msgSend)(screenClass, sel_registerName("mainScreen"));
    id device = ((id (*)(id, SEL))objc_msgSend)(deviceClass, sel_registerName("currentDevice"));
    if (!screen || !device) return false;
    const NSInteger idiom = ((NSInteger (*)(id, SEL))objc_msgSend)(device, sel_registerName("userInterfaceIdiom"));
    const CGRect bounds = ((CGRect (*)(id, SEL))objc_msgSend)(screen, sel_registerName("bounds"));
    const CGRect native = ((CGRect (*)(id, SEL))objc_msgSend)(screen, sel_registerName("nativeBounds"));
    const CGFloat scale = ((CGFloat (*)(id, SEL))objc_msgSend)(screen, sel_registerName("scale"));
    if (outBounds) *outBounds = bounds;
    if (outNative) *outNative = native;
    if (outScale) *outScale = scale;
    if (outIdiom) *outIdiom = idiom;
    return idiom == 0 && scale == 3.0 &&
        native.size.width == 1200.0 && native.size.height == 2670.0 &&
        bounds.size.width == 400.0 && bounds.size.height == 890.0;
}

CGSize adjustedSize(id receiver, SEL selector, NSInteger orientation, CGSize original) {
    if (gInGeometry || !NSThread.isMainThread || (orientation != 1 && orientation != 2)) {
        return original;
    }
    gInGeometry = true;
    CGSize result = original;
    @try {
        CGRect bounds = CGRectZero, native = CGRectZero;
        CGFloat scale = 0;
        NSInteger idiom = -1;
        const bool target = queryHoujiMainScreen(&bounds, &native, &scale, &idiom);
        Insets pad = {0, 0, 0, 0};
        if (gPaddingOriginal && gPaddingSelector) {
            pad = gPaddingOriginal(receiver, gPaddingSelector, orientation, nil);
        }
        const CGFloat width = bounds.size.width - pad.left - pad.right;
        if (target && std::isfinite(width) && std::isfinite(original.width) &&
            std::isfinite(original.height) && original.height > 0 && original.height < 890 &&
            std::isfinite(pad.left) && std::isfinite(pad.right) && pad.left >= 0 && pad.right >= 0 &&
            width >= 300.0 && width <= 400.0) {
            result.width = width;
        }
        if (gReportCount++ < 12) {
            report(@"KB18 %s(%d) %s orig=%.1fx%.1f -> %.1fx%.1f scr=%.0fx%.0f nat=%.0fx%.0f pad=%.1f,%.1f tgt=%d",
                getprogname(), getpid(), sel_getName(selector),
                original.width, original.height, result.width, result.height,
                bounds.size.width, bounds.size.height, native.size.width, native.size.height,
                pad.left, pad.right, (int)target);
        }
    } @catch (NSException *ex) {
        result = original;
        if (gReportCount++ < 12) {
            report(@"KB18 %s(%d) exc %@", getprogname(), getpid(), ex.name);
        }
    }
    gInGeometry = false;
    return result;
}

CGSize sizeReplacement(id receiver, SEL selector, NSInteger orientation) {
    for (const auto &entry : gSizeEntries) {
        if (entry.selector == selector && entry.original) {
            return adjustedSize(receiver, selector, orientation, entry.original(receiver, selector, orientation));
        }
    }
    return CGSizeMake(400.0, 291.0);
}

CGFloat traitsWidthReplacement(id receiver, SEL selector) {
    const CGFloat orig = gTraitsWidthOriginal ? gTraitsWidthOriginal(receiver, selector) : 400.0;
    if (gInGeometry || !NSThread.isMainThread) return orig;
    gInGeometry = true;
    CGFloat result = orig;
    @try {
        CGRect bounds = CGRectZero, native = CGRectZero;
        CGFloat scale = 0;
        NSInteger idiom = -1;
        const bool target = queryHoujiMainScreen(&bounds, &native, &scale, &idiom);
        // Only adjust portrait widths (370..435pt); leave landscape (~852..890pt) untouched.
        if (target && std::isfinite(orig) && orig >= 370.0 && orig <= 435.0) {
            result = bounds.size.width;
        }
        if (gTraitsReportCount++ < 8) {
            report(@"KB18-TRAITS %s(%d) keyboardWidth orig=%.1f -> %.1f tgt=%d",
                getprogname(), getpid(), orig, result, (int)target);
        }
    } @catch (NSException *ex) {
        result = orig;
    }
    gInGeometry = false;
    return result;
}

void installHooks() {
    Class kbCls = NSClassFromString(@"UIKeyboardImpl");
    Class kbMeta = kbCls ? object_getClass(kbCls) : Nil;
    int hookedSize = 0;
    if (kbCls && kbMeta) {
        gPaddingSelector = sel_registerName("deviceSpecificPaddingForInterfaceOrientation:inputMode:");
        Method padM = class_getClassMethod(kbCls, gPaddingSelector);
        if (padM && method_getNumberOfArguments(padM) == 4 &&
            exactType(padM, UINT_MAX, "{UIEdgeInsets=dddd}") &&
            exactType(padM, 2, @encode(NSInteger)) && exactType(padM, 3, "@")) {
            gPaddingOriginal = (PaddingMethod)method_getImplementation(padM);
        }
        for (auto &entry : gSizeEntries) {
            entry.selector = sel_registerName(entry.name);
            Method m = class_getClassMethod(kbCls, entry.selector);
            if (!m || method_getNumberOfArguments(m) != 3 ||
                !exactType(m, UINT_MAX, @encode(CGSize)) ||
                !exactType(m, 2, @encode(NSInteger))) {
                continue;
            }
            entry.original = (SizeMethod)method_getImplementation(m);
            class_replaceMethod(kbMeta, entry.selector, (IMP)sizeReplacement, method_getTypeEncoding(m));
            hookedSize++;
        }
    }

    int hookedTraits = 0;
    Class traitsCls = NSClassFromString(@"UIKBScreenTraits");
    if (traitsCls) {
        gTraitsWidthSelector = sel_registerName("keyboardWidth");
        Method wm = class_getInstanceMethod(traitsCls, gTraitsWidthSelector);
        if (wm && method_getNumberOfArguments(wm) == 2 && exactType(wm, UINT_MAX, @encode(CGFloat))) {
            gTraitsWidthOriginal = (WidthMethod)method_getImplementation(wm);
            class_replaceMethod(traitsCls, gTraitsWidthSelector, (IMP)traitsWidthReplacement, method_getTypeEncoding(wm));
            hookedTraits = 1;
        }
    }
    report(@"KB18-INIT %s(%d) hookedSize=%d pad=%d hookedTraits=%d",
        getprogname(), getpid(), hookedSize, gPaddingOriginal != nullptr, hookedTraits);
}

__attribute__((constructor))
void houjiKeyboardGeometryStart() {
    const char *proc = getprogname();
    if (!proc) return;
    @autoreleasepool {
        report(@"KB18-LOAD %s(%d)", proc, getpid());
        if (NSClassFromString(@"UIKeyboardImpl") != Nil) {
            installHooks();
            return;
        }
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        installHooks();
    });
}

} // namespace
