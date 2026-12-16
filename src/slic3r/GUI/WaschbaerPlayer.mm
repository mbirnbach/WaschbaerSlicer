#import "WaschbaerPlayer.h"

#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <ImageIO/ImageIO.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>

#include <boost/log/trivial.hpp>

#include "slic3r/Utils/WaschbaerLan/CameraTunnel.hpp"

using Slic3r::Waschbaer::CameraTunnel;
using Slic3r::Waschbaer::CameraUrl;
namespace h264 = Slic3r::Waschbaer::h264;

namespace {

int64_t now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

CMVideoFormatDescriptionRef make_format(const h264::Bytes &sps, const h264::Bytes &pps)
{
    if (sps.empty() || pps.empty()) return nullptr;
    const uint8_t *sets[]  = {sps.data(), pps.data()};
    const size_t   sizes[] = {sps.size(), pps.size()};
    CMVideoFormatDescriptionRef format = nullptr;
    const OSStatus err = CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault, 2, sets, sizes, 4, &format);
    if (err != noErr) {
        BOOST_LOG_TRIVIAL(warning) << "Waschbaer camera: H.264 format not accepted: " << err;
        return nullptr;
    }
    return format;
}

// CoreMedia wants a 4 byte length in front of every NAL unit instead of a start
// code. The depacketizer only writes 4 byte start codes, so the size stays the same.
// SPS and PPS are in the format description and must not be in the sample.
h264::Bytes to_length_prefixed(const h264::Bytes &in)
{
    auto is_start = [&in](size_t i) { return i + 4 <= in.size() && in[i] == 0 && in[i + 1] == 0 && in[i + 2] == 0 && in[i + 3] == 1; };
    h264::Bytes out;
    out.reserve(in.size());
    size_t pos = 0;
    while (is_start(pos)) {
        const size_t begin = pos + 4;
        pos = begin;
        while (pos < in.size() && !is_start(pos)) ++pos;
        const uint32_t size = uint32_t(pos - begin);
        if (size == 0) continue;
        const int type = in[begin] & 0x1f;
        if (type == 7 || type == 8) continue;
        const uint8_t prefix[4] = {uint8_t(size >> 24), uint8_t(size >> 16), uint8_t(size >> 8), uint8_t(size)};
        out.insert(out.end(), prefix, prefix + 4);
        out.insert(out.end(), in.begin() + begin, in.begin() + pos);
    }
    return out;
}

// Live picture: show it as soon as it is decoded.
void mark_live(CMSampleBufferRef sample, bool key)
{
    CFArrayRef             list = CMSampleBufferGetSampleAttachmentsArray(sample, true);
    CFMutableDictionaryRef info = (CFMutableDictionaryRef) CFArrayGetValueAtIndex(list, 0);
    CFDictionarySetValue(info, kCMSampleAttachmentKey_DisplayImmediately, kCFBooleanTrue);
    if (!key) CFDictionarySetValue(info, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
}

CMSampleBufferRef make_sample(const h264::AccessUnit &au, CMVideoFormatDescriptionRef format)
{
    const h264::Bytes data = to_length_prefixed(au.data);
    if (data.empty()) return nullptr;

    CMBlockBufferRef block = nullptr;
    OSStatus err = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, data.size(), kCFAllocatorDefault, nullptr, 0, data.size(),
                                                      kCMBlockBufferAssureMemoryNowFlag, &block);
    if (err == noErr) err = CMBlockBufferReplaceDataBytes(data.data(), block, 0, data.size());
    CMSampleBufferRef sample = nullptr;
    if (err == noErr) {
        const size_t       size   = data.size();
        CMSampleTimingInfo timing = {kCMTimeInvalid, CMTimeMake(au.rtp_time, 90000), kCMTimeInvalid};
        err = CMSampleBufferCreateReady(kCFAllocatorDefault, block, format, 1, 1, &timing, 1, &size, &sample);
    }
    if (block) CFRelease(block);
    if (err != noErr) return nullptr;

    mark_live(sample, au.key);
    return sample;
}

// A decoded picture that the display layer can show, from a whole JPEG file.
CMSampleBufferRef make_jpeg_sample(const h264::AccessUnit &au)
{
    CFDataRef        data   = CFDataCreate(kCFAllocatorDefault, au.data.data(), CFIndex(au.data.size()));
    CGImageSourceRef source = data ? CGImageSourceCreateWithData(data, nullptr) : nullptr;
    CGImageRef       image  = source ? CGImageSourceCreateImageAtIndex(source, 0, nullptr) : nullptr;
    if (source) CFRelease(source);
    if (data) CFRelease(data);
    if (!image) return nullptr;

    const size_t  width = CGImageGetWidth(image), height = CGImageGetHeight(image);
    NSDictionary *options = @{(id) kCVPixelBufferIOSurfacePropertiesKey: @{}, (id) kCVPixelBufferCGBitmapContextCompatibilityKey: @YES};
    CVPixelBufferRef pixels = nullptr;
    bool drawn = false;
    if (CVPixelBufferCreate(kCFAllocatorDefault, width, height, kCVPixelFormatType_32BGRA, (CFDictionaryRef) options, &pixels) == kCVReturnSuccess) {
        CVPixelBufferLockBaseAddress(pixels, 0);
        CGColorSpaceRef space   = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGContextRef    context = CGBitmapContextCreate(CVPixelBufferGetBaseAddress(pixels), width, height, 8, CVPixelBufferGetBytesPerRow(pixels), space,
                                                        uint32_t(kCGImageAlphaNoneSkipFirst) | uint32_t(kCGBitmapByteOrder32Little));
        if (context) {
            CGContextDrawImage(context, CGRectMake(0, 0, width, height), image);
            CGContextRelease(context);
            drawn = true;
        }
        CGColorSpaceRelease(space);
        CVPixelBufferUnlockBaseAddress(pixels, 0);
    }
    CGImageRelease(image);

    CMSampleBufferRef           sample = nullptr;
    CMVideoFormatDescriptionRef format = nullptr;
    if (drawn && CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pixels, &format) == noErr) {
        CMSampleTimingInfo timing = {kCMTimeInvalid, CMTimeMake(au.rtp_time, 90000), kCMTimeInvalid};
        CMSampleBufferCreateReadyWithImageBuffer(kCFAllocatorDefault, pixels, format, &timing, &sample);
    }
    if (format) CFRelease(format);
    if (pixels) CVPixelBufferRelease(pixels);
    if (sample) mark_live(sample, true);
    return sample;
}

} // namespace

@implementation WaschbaerPlayer {
    AVSampleBufferDisplayLayer *_layer;
    CameraTunnel                _tunnel;
    std::thread                 _thread;
    std::atomic<bool>           _stop;
    std::mutex                  _callbacks; // guards the four members below
    void (*_logger)(void const *, int, char const *);
    void const *_loggerContext;
    void (*_firstFrame)(void const *, const BambuFirstFrameInfo *);
    void const *_firstFrameContext;
}

- (instancetype) initWithDisplayLayer: (AVSampleBufferDisplayLayer *) layer
{
    self = [super init];
    if (self) _layer = [layer retain];
    return self;
}

- (void) dealloc
{
    [self close];
    [_layer release];
    [super dealloc];
}

- (int) open: (char const *) url
{
    [self close];
    CameraUrl target;
    const auto parsed = CameraTunnel::parse_url(url ? url : "", target);
    if (parsed != CameraTunnel::Ok) {
        BOOST_LOG_TRIVIAL(warning) << "Waschbaer camera: this printer's camera connection is not supported";
        return parsed;
    }
    return _tunnel.open(target);
}

- (NSSize) videoSize
{
    int width = 0, height = 0;
    _tunnel.video_size(width, height);
    return NSMakeSize(width, height);
}

- (int) play
{
    if (_thread.joinable()) return 0;
    _stop   = false;
    _thread = std::thread([self] { [self render]; }); // close() joins it, so self stays valid
    return 0;
}

- (void) close
{
    _stop = true;
    _tunnel.close();
    if (_thread.joinable()) _thread.join();
}

- (void) setLogger: (void (*)(void const *, int, char const *)) logger withContext: (void const *) context
{
    std::lock_guard<std::mutex> l(_callbacks);
    _logger        = logger;
    _loggerContext = context;
}

- (void) setFirstFrameCallback: (void (*)(void const *, const BambuFirstFrameInfo *)) cb withContext: (void const *) ctx
{
    std::lock_guard<std::mutex> l(_callbacks);
    _firstFrame        = cb;
    _firstFrameContext = ctx;
}

- (void) render
{
    CMVideoFormatDescriptionRef format = nullptr;
    h264::Bytes                 sps, pps;
    BambuFirstFrameInfo         first = {};
    uint64_t                    shown = 0;
    bool                        need_key = true;
    int                         result = CameraTunnel::Ok;

    while (!_stop) {
        h264::AccessUnit au;
        result = _tunnel.read(au, 200);
        if (result == CameraTunnel::WouldBlock) continue;
        if (result != CameraTunnel::Ok) break;
        @autoreleasepool {
            if (first.first_packet_ms == 0) first.first_packet_ms = now_ms();
            if (_layer.status == AVQueuedSampleBufferRenderingStatusFailed) {
                BOOST_LOG_TRIVIAL(warning) << "Waschbaer camera: display failed, restarting at the next key frame: "
                                           << (_layer.error ? _layer.error.localizedDescription.UTF8String : "");
                [_layer flush];
                need_key = true;
            }
            if (need_key && !au.key) continue;
            if (!_layer.readyForMoreMediaData) { need_key = true; continue; }
            if (au.key && !_tunnel.jpeg()) {
                h264::Bytes new_sps, new_pps;
                if (!h264::leading_parameter_sets(au, new_sps, new_pps)) continue;
                if (!format || new_sps != sps || new_pps != pps) {
                    CMVideoFormatDescriptionRef fresh = make_format(new_sps, new_pps);
                    if (!fresh) { need_key = true; continue; }
                    if (format) CFRelease(format);
                    format = fresh;
                    sps    = new_sps;
                    pps    = new_pps;
                }
            }
            CMSampleBufferRef sample = _tunnel.jpeg() ? make_jpeg_sample(au) : make_sample(au, format);
            if (!sample) { need_key = true; continue; }
            need_key = false;
            [_layer enqueueSampleBuffer: sample];
            CFRelease(sample);
            if (++shown == 1) {
                const NSSize size = [self videoSize];
                first.decode_ms = first.render_ms = now_ms();
                first.codec     = _tunnel.jpeg() ? 1 : 0; // Bambu_VideoSubType
                first.width     = int(size.width);
                first.height    = int(size.height);
                BOOST_LOG_TRIVIAL(info) << "Waschbaer camera: first picture handed to the display, " << first.width << "x" << first.height;
                std::lock_guard<std::mutex> l(_callbacks);
                if (_firstFrame) _firstFrame(_firstFrameContext, &first);
            }
        }
    }
    if (format) CFRelease(format);
    BOOST_LOG_TRIVIAL(info) << "Waschbaer camera: player finished after " << shown << " pictures";

    if (!_stop) {
        // The stream ended by itself. wxMediaCtrl2 takes the code from the brackets,
        // and a negative level as "stopped".
        const std::string message = "Waschbaer camera: stream ended [" + std::to_string(result) + "]";
        std::lock_guard<std::mutex> l(_callbacks);
        if (_logger) {
            _logger(_loggerContext, 1, message.c_str());
            _logger(_loggerContext, -1, "Waschbaer camera: stopped");
        }
    }
}

@end
