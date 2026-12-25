#pragma once

#ifdef __OBJC__
#import <Cocoa/Cocoa.h>
#import <CoreVideo/CoreVideo.h>

#ifndef SYPHONLOG
#define SYPHONLOG(format, ...) do {} while (0)
#endif
#endif
