// Waschbaer Slicer: camera player for macOS, used in place of the BambuPlayer
// class from Bambu's closed library. Implements the methods of BambuPlayer.h
// that wxMediaCtrl2 needs; the optional ones (track reporter, session end) are
// left out, wxMediaCtrl2 checks for them.
#import <AVFoundation/AVFoundation.h>
#import <Foundation/Foundation.h>

#import "BambuPlayer/BambuPlayer.h"

@interface WaschbaerPlayer : NSObject

- (instancetype) initWithDisplayLayer: (AVSampleBufferDisplayLayer *) layer;
// Connects and starts the stream, blocking. 0 or a CameraTunnel::Result.
- (int) open: (char const *) url;
- (NSSize) videoSize;
- (int) play;
- (void) close;

- (void) setLogger: (void (*)(void const *context, int level, char const *msg)) logger withContext: (void const *) context;
- (void) setFirstFrameCallback: (void (*)(void const *ctx, const BambuFirstFrameInfo *info)) cb withContext: (void const *) ctx;

@end
