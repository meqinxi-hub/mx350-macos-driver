#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/IOKitLib.h>
#import <dlfcn.h>
#include <stdio.h>

typedef Boolean (*CanChangeFn)(CGDirectDisplayID);
typedef int (*GetBrightnessFn)(CGDirectDisplayID, float *);
typedef int (*SetBrightnessFn)(CGDirectDisplayID, float);
typedef double (*CoreGetFn)(CGDirectDisplayID);
typedef int (*CoreSetFn)(CGDirectDisplayID, double);

int main(int argc, char **argv) {
    @autoreleasepool {
        CGDirectDisplayID displays[8]; uint32_t count = 0;
        CGGetActiveDisplayList(8, displays, &count);
        printf("active displays=%u main=%u\n", count, CGMainDisplayID());
        void *h = dlopen("/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices", RTLD_NOW);
        CanChangeFn can = h ? (CanChangeFn)dlsym(h, "DisplayServicesCanChangeBrightness") : NULL;
        GetBrightnessFn get = h ? (GetBrightnessFn)dlsym(h, "DisplayServicesGetBrightness") : NULL;
        SetBrightnessFn set = h ? (SetBrightnessFn)dlsym(h, "DisplayServicesSetBrightness") : NULL;
        void *cd = dlopen("/System/Library/Frameworks/CoreDisplay.framework/CoreDisplay", RTLD_NOW);
        CoreGetFn cget = cd ? (CoreGetFn)dlsym(cd, "CoreDisplay_Display_GetUserBrightness") : NULL;
        CoreSetFn cset = cd ? (CoreSetFn)dlsym(cd, "CoreDisplay_Display_SetUserBrightness") : NULL;
        for (uint32_t i = 0; i < count; i++) {
            CGDirectDisplayID d = displays[i];
            float b = -1; int gr = get ? get(d, &b) : -999;
            double cb = cget ? cget(d) : -999;
            printf("display[%u]=%u can=%d get=%d brightness=%.4f coreGet=%.4f\n",
                   i, d, can ? can(d) : -1, gr, b, cb);
        }
        if (argc > 1) {
            double v = strtod(argv[1], NULL);
            CGDirectDisplayID d = CGMainDisplayID();
            printf("set target=%.3f\n", v);
            if (set) printf("DisplayServicesSet=%d\n", set(d, (float)v));
            if (cset) printf("CoreDisplaySet=%d\n", cset(d, v));
            sleep(1);
            float b = -1; int gr = get ? get(d, &b) : -999;
            printf("after get=%d brightness=%.4f coreGet=%.4f\n", gr, b, cget ? cget(d) : -999);
        }
    }
    return 0;
}
