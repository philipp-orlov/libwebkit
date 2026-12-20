// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Video and audio on macOS: AVPlayer plays the file, an AVPlayerItemVideoOutput gives the picture. AVPlayer loads a local
// file itself. For an http or https file it gets a URL of its own scheme, and the engine's loader gives it the bytes.
// AVPlayer plays no WebM: for a WebM file the engine reads the file (webm.cpp), and VideoToolbox decodes the VP9 frames.

#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <QuartzCore/QuartzCore.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <VideoToolbox/VideoToolbox.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

#include "platform/mac/draw_mac.hpp"
#include "platform/webm.hpp"

/// Gives AVFoundation the bytes of a file of the scheme "motor-media" (the real URL with another scheme): the engine
/// loads each range that it asks for, at most kChunk bytes for each request, as many times as needed.
@interface WebkitMediaLoader : NSObject <AVAssetResourceLoaderDelegate>
- (instancetype)initWithFetch:(webkit::platform::MediaFetch)fetch;
@end

@implementation WebkitMediaLoader {
    webkit::platform::MediaFetch _fetch;
}

static constexpr std::uint64_t kChunk = 2 << 20;

- (instancetype)initWithFetch:(webkit::platform::MediaFetch)fetch
{
    self = [super init];
    if (self)
        _fetch = std::move(fetch);
    return self;
}

- (BOOL)resourceLoader:(AVAssetResourceLoader*)loader shouldWaitForLoadingOfRequestedResource:(AVAssetResourceLoadingRequest*)request
{
    [self load:request];
    return YES;
}

/// Load the next part of what `request` asks for. A short answer (fewer bytes than asked) ends the request.
/// (Called on the main queue.)
- (void)load:(AVAssetResourceLoadingRequest*)request
{
    if (request.isCancelled || request.isFinished)
        return;
    AVAssetResourceLoadingDataRequest* data = request.dataRequest;
    const std::uint64_t from = data ? std::uint64_t(data.currentOffset) : 0;
    std::uint64_t to = from + kChunk - 1;
    if (data && !data.requestsAllDataToEndOfResource)
        to = std::min<std::uint64_t>(to, std::uint64_t(data.requestedOffset) + std::uint64_t(data.requestedLength) - 1);
    if (!data)
        to = 1;  // (the content information only)
    __weak WebkitMediaLoader* weakSelf = self;
    _fetch(from, to, [weakSelf, request, from, to](webkit::platform::MediaBytes&& b) {
        WebkitMediaLoader* strongSelf = weakSelf;
        if (!strongSelf || request.isCancelled || request.isFinished)
            return;
        if (!b.ok) {
            [request finishLoadingWithError:[NSError errorWithDomain:NSURLErrorDomain code:NSURLErrorCannotLoadFromNetwork userInfo:nil]];
            return;
        }
        if (AVAssetResourceLoadingContentInformationRequest* info = request.contentInformationRequest) {
            NSString* mime = [NSString stringWithUTF8String:b.mimeType.c_str()];
            info.contentType = [UTType typeWithMIMEType:mime].identifier ?: AVFileTypeMPEG4;
            info.contentLength = (long long)b.total;
            info.byteRangeAccessSupported = b.ranges;
        }
        AVAssetResourceLoadingDataRequest* data = request.dataRequest;
        if (!data) {
            [request finishLoading];
            return;
        }
        if (!b.bytes.empty())
            [data respondWithData:[NSData dataWithBytes:b.bytes.data() length:b.bytes.size()]];
        const std::uint64_t next = from + b.bytes.size();
        const std::uint64_t end = data.requestsAllDataToEndOfResource ? b.total
                                                                       : std::uint64_t(data.requestedOffset) + std::uint64_t(data.requestedLength);
        if (b.bytes.empty() || next >= std::min(end, b.total) || next <= to)
            [request finishLoading];
        else
            [strongSelf load:request];
    });
}

@end

namespace webkit::platform {

namespace {

class MacMediaPlayer final : public MediaPlayer
{
public:
    MacMediaPlayer(NSURL* url, MediaFetch fetch)
    {
        AVURLAsset* asset;
        if (fetch) {
            NSURLComponents* own = [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:NO];
            own.scheme = @"motor-media";
            asset = [AVURLAsset URLAssetWithURL:own.URL options:nil];
            loader_ = [[WebkitMediaLoader alloc] initWithFetch:std::move(fetch)];  // (the asset keeps only a weak one)
            [asset.resourceLoader setDelegate:loader_ queue:dispatch_get_main_queue()];
        } else {
            asset = [AVURLAsset URLAssetWithURL:url options:nil];
        }
        item_ = [AVPlayerItem playerItemWithAsset:asset];
        output_ = [[AVPlayerItemVideoOutput alloc]
            initWithPixelBufferAttributes:@{(NSString*)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA)}];
        [item_ addOutput:output_];
        player_ = [AVPlayer playerWithPlayerItem:item_];
        player_.actionAtItemEnd = AVPlayerActionAtItemEndPause;
        // (The block holds the flag, not the player: the notification can come after the player went.)
        std::shared_ptr<bool> ended = ended_;
        observer_ = [NSNotificationCenter.defaultCenter addObserverForName:AVPlayerItemDidPlayToEndTimeNotification
                                                                    object:item_
                                                                     queue:NSOperationQueue.mainQueue
                                                                usingBlock:^(NSNotification*) {
                                                                    *ended = true;
                                                                }];
    }
    ~MacMediaPlayer() override
    {
        [NSNotificationCenter.defaultCenter removeObserver:observer_];
        [player_ pause];
        [item_ removeOutput:output_];
    }

    MediaState state() override
    {
        MediaState s;
        s.failed = item_.status == AVPlayerItemStatusFailed;
        s.ready = item_.status == AVPlayerItemStatusReadyToPlay;
        s.ended = *ended_;
        s.stalled = player_.timeControlStatus == AVPlayerTimeControlStatusWaitingToPlayAtSpecifiedRate;
        const double time = CMTimeGetSeconds(player_.currentTime);
        s.time = std::isfinite(time) ? time : 0;
        if (s.ready) {
            const CMTime duration = item_.duration;
            s.duration = CMTIME_IS_INDEFINITE(duration) ? std::numeric_limits<double>::infinity() : CMTimeGetSeconds(duration);
            if (std::isnan(s.duration))
                s.duration = 0;
            s.width = int(std::lround(item_.presentationSize.width));
            s.height = int(std::lround(item_.presentationSize.height));
            for (NSValue* value in item_.loadedTimeRanges) {
                const CMTimeRange range = value.CMTimeRangeValue;
                const double start = CMTimeGetSeconds(range.start), end = CMTimeGetSeconds(CMTimeRangeGetEnd(range));
                if (start <= s.time + 0.1 && end > s.buffered)
                    s.buffered = end;
            }
        }
        return s;
    }

    void play() override
    {
        playing_ = true;
        player_.rate = float(rate_);
    }
    void pause() override
    {
        playing_ = false;
        [player_ pause];
    }
    void seek(double seconds) override
    {
        *ended_ = false;
        [player_ seekToTime:CMTimeMakeWithSeconds(seconds, 600) toleranceBefore:kCMTimeZero toleranceAfter:kCMTimeZero];
    }
    void setVolume(float volume, bool muted) override
    {
        player_.volume = volume;
        player_.muted = muted;
    }
    void setRate(double rate) override
    {
        rate_ = rate;
        if (playing_)
            player_.rate = float(rate);
    }

    std::shared_ptr<Image> frame() override
    {
        const CMTime time = [output_ itemTimeForHostTime:CACurrentMediaTime()];
        if ([output_ hasNewPixelBufferForItemTime:time]) {
            if (CVPixelBufferRef buffer = [output_ copyPixelBufferForItemTime:time itemTimeForDisplay:nil]) {
                CGImageRef image = nullptr;
                if (VTCreateCGImageFromCVPixelBuffer(buffer, nullptr, &image) == noErr && image) {
                    frame_ = makeImage(image);
                    frame_->transient = true;
                }
                CVBufferRelease(buffer);
            }
        }
        return frame_;
    }

private:
    WebkitMediaLoader* loader_ = nil;
    AVPlayerItem* item_;
    AVPlayerItemVideoOutput* output_;
    AVPlayer* player_;
    id observer_;
    std::shared_ptr<bool> ended_ = std::make_shared<bool>(false);
    std::shared_ptr<Image> frame_;
    double rate_ = 1;
    bool playing_ = false;
};


/// The color configuration of a VP9 stream from the header of a keyframe (the "vpcC" record that VideoToolbox needs).
struct Vp9Config
{
    int profile = 0;
    int bitDepth = 8;
    int subsampling = 1;  ///< 0, 1: 4:2:0; 2: 4:2:2; 3: 4:4:4
    bool fullRange = false;
};

/// The VP9 decoder of the system (registered at the first call); false: there is none.
bool vp9Decoder()
{
    static const bool available = [] {
        VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_VP9);
        return VTIsHardwareDecodeSupported(kCMVideoCodecType_VP9);
    }();
    return available;
}

bool vp9Config(std::string_view frame, Vp9Config& c)
{
    std::size_t bit = 0;
    auto read = [&](int n) {
        int v = 0;
        for (int i = 0; i < n; ++i, ++bit)
            v = v << 1 | (bit / 8 < frame.size() ? (std::uint8_t(frame[bit / 8]) >> (7 - bit % 8)) & 1 : 0);
        return v;
    };
    if (frame.size() < 10 || read(2) != 2)
        return false;
    const int low = read(1);
    c.profile = read(1) << 1 | low;
    if (c.profile == 3)
        read(1);
    if (read(1) || read(1))  // (show_existing_frame; frame_type 1 is no keyframe)
        return false;
    read(2);  // (show_frame, error_resilient_mode)
    if (read(24) != 0x498342)
        return false;
    c.bitDepth = c.profile >= 2 ? (read(1) ? 12 : 10) : 8;
    const int colorSpace = read(3);
    if (colorSpace != 7) {  // (not RGB)
        c.fullRange = read(1);
        if (c.profile == 1 || c.profile == 3) {
            const int x = read(1), y = read(1);
            c.subsampling = x && y ? 1 : x ? 2 : 3;
        }
    } else {
        c.fullRange = true;
        c.subsampling = 3;
    }
    return true;
}

/// A WebM file (VP9 video; the sound does not play): the engine's loader gives the bytes in order, the demuxer finds the
/// frames, and VideoToolbox decodes the frame of the time now. The clock is the host time.
class WebmPlayer final : public MediaPlayer
{
public:
    /// `first`: the bytes of the file from its start that the caller has already.
    WebmPlayer(MediaFetch fetch, MediaBytes&& first) : fetch_(std::move(fetch))
    {
        total_ = first.total;
        received(std::move(first.bytes));
    }
    /// A local file.
    explicit WebmPlayer(NSData* data)
    {
        total_ = data.length;
        received(std::string(static_cast<const char*>(data.bytes), data.length));
    }
    ~WebmPlayer() override
    {
        *alive_ = false;
        if (session_) {
            VTDecompressionSessionInvalidate(session_);
            CFRelease(session_);
        }
        if (format_)
            CFRelease(format_);
    }

    MediaState state() override
    {
        MediaState s;
        s.failed = failed_ || demuxer_.failed();
        s.ready = !s.failed && session_ && !frames_.empty();
        if (!s.ready)
            return s;
        const double last = demuxer_.frames()[frames_.back()].time;
        const double step = frames_.size() > 1 ? last - demuxer_.frames()[frames_[frames_.size() - 2]].time : 0;
        s.duration = demuxer_.duration() > 0 ? demuxer_.duration() : complete_ ? last + step : last;
        s.buffered = complete_ ? s.duration : last;
        s.time = now();
        if (playing_ && complete_ && s.time >= s.duration) {
            pause();
            base_ = s.duration;
            ended_ = true;
        } else if (playing_ && !complete_ && s.time > s.buffered) {
            base_ = s.buffered;  // (the clock waits for the data)
            baseHost_ = CACurrentMediaTime();
            s.stalled = true;
        }
        s.time = std::min(now(), s.duration);
        s.ended = ended_;
        const webm::Track* video = demuxer_.video();
        s.width = video->width;
        s.height = video->height;
        return s;
    }

    void play() override
    {
        if (playing_)
            return;
        baseHost_ = CACurrentMediaTime();
        playing_ = true;
    }
    void pause() override
    {
        base_ = now();
        playing_ = false;
    }
    void seek(double seconds) override
    {
        base_ = std::max(0.0, seconds);
        baseHost_ = CACurrentMediaTime();
        ended_ = false;
    }
    void setVolume(float, bool) override {}
    void setRate(double rate) override
    {
        base_ = now();
        baseHost_ = CACurrentMediaTime();
        rate_ = rate;
    }

    std::shared_ptr<Image> frame() override
    {
        if (!session_ || frames_.empty())
            return frame_;
        // The last frame at or before the time now, and the keyframe that it needs.
        const double time = now() + 1e-6;
        const auto at = std::upper_bound(frames_.begin(), frames_.end(), time,
                                         [&](double t, std::size_t i) { return t < demuxer_.frames()[i].time; });
        const std::ptrdiff_t target = std::max<std::ptrdiff_t>(0, at - frames_.begin() - 1);
        if (target == shown_)
            return frame_;
        std::ptrdiff_t key = target;
        while (key > 0 && !demuxer_.frames()[frames_[std::size_t(key)]].key)
            --key;
        const std::ptrdiff_t from = decoded_ >= key && decoded_ < target ? decoded_ + 1 : key;
        CVImageBufferRef picture = nullptr;
        for (std::ptrdiff_t i = from; i <= target; ++i) {
            const webm::Frame& f = demuxer_.frames()[frames_[std::size_t(i)]];
            CVImageBufferRef* out = i == target ? &picture : nullptr;
            if (!decode(f, out)) {
                decoded_ = -1;
                return frame_;
            }
            decoded_ = i;
        }
        shown_ = target;
        if (picture) {
            CGImageRef image = nullptr;
            if (VTCreateCGImageFromCVPixelBuffer(picture, nullptr, &image) == noErr && image) {
                frame_ = makeImage(image);
                frame_->transient = true;
            }
            CVBufferRelease(picture);
        }
        return frame_;
    }

private:
    double now() const { return playing_ ? base_ + (CACurrentMediaTime() - baseHost_) * rate_ : base_; }

    /// The next bytes of the file came: read them, and load the next part.
    void received(std::string&& bytes)
    {
        loaded_ += bytes.size();
        if (!demuxer_.append(bytes))
            return;
        const webm::Track* video = demuxer_.tracksKnown() ? demuxer_.video() : nullptr;
        if (demuxer_.tracksKnown() && (!video || video->codec != "V_VP9")) {
            failed_ = true;  // (no video that the system decodes)
            return;
        }
        for (; scanned_ < demuxer_.frames().size(); ++scanned_)
            if (video && demuxer_.frames()[scanned_].track == video->number &&
                (!frames_.empty() || demuxer_.frames()[scanned_].key))  // (from the first keyframe)
                frames_.push_back(scanned_);
        if (!session_ && !frames_.empty() && !startDecoder(*video, demuxer_.bytes(demuxer_.frames()[frames_[0]])))
            failed_ = true;
        if (bytes.empty() || loaded_ >= total_ || !fetch_) {
            demuxer_.finish();
            complete_ = true;
            return;
        }
        std::weak_ptr<bool> alive = alive_;
        fetch_(loaded_, loaded_ + kChunk - 1, [this, alive](MediaBytes&& b) {
            if (alive.expired())
                return;
            if (!b.ok) {
                failed_ = frames_.empty();
                complete_ = true;  // (what came plays)
                return;
            }
            received(std::move(b.bytes));
        });
    }

    bool startDecoder(const webm::Track& video, std::string_view keyframe)
    {
        Vp9Config c;
        if (!vp9Decoder() || !vp9Config(keyframe, c))
            return false;
        const std::uint8_t vpcc[12] = {1, 0, 0, 0, std::uint8_t(c.profile), 0, std::uint8_t(c.bitDepth << 4 | c.subsampling << 1 | c.fullRange),
                                       std::uint8_t(video.primaries), std::uint8_t(video.transfer), std::uint8_t(video.matrix), 0, 0};
        NSDictionary* extensions = @{
            (NSString*)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms: @{@"vpcC": [NSData dataWithBytes:vpcc length:sizeof vpcc]}
        };
        if (CMVideoFormatDescriptionCreate(nullptr, kCMVideoCodecType_VP9, video.width, video.height, (__bridge CFDictionaryRef)extensions,
                                           &format_) != noErr)
            return false;
        NSDictionary* attributes = @{(NSString*)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA)};
        return VTDecompressionSessionCreate(nullptr, format_, nullptr, (__bridge CFDictionaryRef)attributes, nullptr, &session_) == noErr;
    }

    /// Decodes `f` (synchronously); `picture`: where the image goes, or null for a frame that only the next ones need.
    bool decode(const webm::Frame& f, CVImageBufferRef* picture)
    {
        const std::string_view bytes = demuxer_.bytes(f);
        CMBlockBufferRef block = nullptr;
        if (CMBlockBufferCreateWithMemoryBlock(nullptr, const_cast<char*>(bytes.data()), bytes.size(), kCFAllocatorNull, nullptr, 0, bytes.size(),
                                               0, &block) != noErr)
            return false;
        CMSampleBufferRef sample = nullptr;
        const CMSampleTimingInfo timing = {kCMTimeInvalid, CMTimeMakeWithSeconds(f.time, 90000), kCMTimeInvalid};
        const std::size_t size = bytes.size();
        const OSStatus made = CMSampleBufferCreateReady(nullptr, block, format_, 1, 1, &timing, 1, &size, &sample);
        CFRelease(block);
        if (made != noErr)
            return false;
        __block OSStatus result = noErr;
        const OSStatus status = VTDecompressionSessionDecodeFrameWithOutputHandler(
            session_, sample, picture ? 0 : kVTDecodeFrame_DoNotOutputFrame, nullptr,
            ^(OSStatus decodeStatus, VTDecodeInfoFlags, CVImageBufferRef image, CMTime, CMTime) {
                result = decodeStatus;
                if (picture && image && !*picture)
                    *picture = CVBufferRetain(image);
            });
        VTDecompressionSessionWaitForAsynchronousFrames(session_);
        CFRelease(sample);
        return status == noErr && result == noErr;
    }

    MediaFetch fetch_;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    webm::Demuxer demuxer_;
    std::uint64_t total_ = 0, loaded_ = 0;
    bool complete_ = false;  ///< all the file is here (or the rest failed to load)
    bool failed_ = false;
    std::size_t scanned_ = 0;          ///< the frames of the demuxer looked at
    std::vector<std::size_t> frames_;  ///< the video frames (indexes in the demuxer's), from the first keyframe
    CMVideoFormatDescriptionRef format_ = nullptr;
    VTDecompressionSessionRef session_ = nullptr;
    std::ptrdiff_t decoded_ = -1, shown_ = -1;
    std::shared_ptr<Image> frame_;
    bool playing_ = false, ended_ = false;
    double base_ = 0, baseHost_ = 0, rate_ = 1;
};

bool isWebm(std::string_view bytes) { return bytes.size() >= 4 && bytes.substr(0, 4) == "\x1A\x45\xDF\xA3"; }

/// A file from a server: the first bytes tell the kind (WebM or a kind of AVPlayer). The calls that come before keep
/// their effect for the player that follows.
class SniffingPlayer final : public MediaPlayer
{
public:
    SniffingPlayer(NSURL* url, MediaFetch fetch)
    {
        std::weak_ptr<bool> alive = alive_;
        fetch(0, kSniff - 1, [this, alive, url, fetch](MediaBytes&& b) {
            if (alive.expired())
                return;
            if (b.ok && isWebm(b.bytes))
                inner_ = std::make_unique<WebmPlayer>(fetch, std::move(b));
            else if (b.ok)
                inner_ = std::make_unique<MacMediaPlayer>(url, fetch);
            else {
                failed_ = true;
                return;
            }
            inner_->setVolume(volume_, muted_);
            inner_->setRate(rate_);
            if (seek_ >= 0)
                inner_->seek(seek_);
            if (playing_)
                inner_->play();
        });
    }
    ~SniffingPlayer() override { *alive_ = false; }

    MediaState state() override
    {
        if (inner_)
            return inner_->state();
        MediaState s;
        s.failed = failed_;
        return s;
    }
    void play() override { inner_ ? inner_->play() : void(playing_ = true); }
    void pause() override { inner_ ? inner_->pause() : void(playing_ = false); }
    void seek(double seconds) override { inner_ ? inner_->seek(seconds) : void(seek_ = seconds); }
    void setVolume(float volume, bool muted) override
    {
        volume_ = volume;
        muted_ = muted;
        if (inner_)
            inner_->setVolume(volume, muted);
    }
    void setRate(double rate) override
    {
        rate_ = rate;
        if (inner_)
            inner_->setRate(rate);
    }
    std::shared_ptr<Image> frame() override { return inner_ ? inner_->frame() : nullptr; }

private:
    static constexpr std::uint64_t kSniff = 4096;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    std::unique_ptr<MediaPlayer> inner_;
    bool failed_ = false, playing_ = false, muted_ = false;
    float volume_ = 1;
    double rate_ = 1, seek_ = -1;
};

}  // namespace

std::unique_ptr<MediaPlayer> createMacMediaPlayer(const std::string& url, MediaFetch fetch)
{
    @autoreleasepool {
        NSURL* nsUrl = [NSURL URLWithString:[NSString stringWithUTF8String:url.c_str()]];
        NSString* scheme = nsUrl.scheme.lowercaseString;
        if (!nsUrl || !([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"] || [scheme isEqualToString:@"file"]))
            return nullptr;
        if (!fetch && ![scheme isEqualToString:@"file"])
            return nullptr;  // (the system makes no request of its own)
        if ([scheme isEqualToString:@"file"]) {
            NSData* data = [NSData dataWithContentsOfFile:nsUrl.path options:NSDataReadingMappedIfSafe error:nil];
            if (data && isWebm(std::string_view(static_cast<const char*>(data.bytes), data.length)))
                return std::make_unique<WebmPlayer>(data);
            return std::make_unique<MacMediaPlayer>(nsUrl, MediaFetch());
        }
        return std::make_unique<SniffingPlayer>(nsUrl, std::move(fetch));
    }
}

/// WebM: VP9 video (no sound plays, so a type with an audio codec is not offered).
static std::string canPlayWebm(NSString* type)
{
    if (!vp9Decoder())
        return {};
    const NSRange codecs = [type rangeOfString:@"codecs" options:NSCaseInsensitiveSearch];
    if (codecs.location == NSNotFound)
        return "maybe";
    NSString* list = [type substringFromIndex:NSMaxRange(codecs)];
    list = [list stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@" =\"'"]];
    for (NSString* item in [list componentsSeparatedByString:@","]) {
        NSString* codec = [item stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@" \"'"]].lowercaseString;
        if (!([codec isEqualToString:@"vp9"] || [codec hasPrefix:@"vp09."]))
            return {};
    }
    return "probably";
}

std::string canPlayMacMedia(std::string_view type)
{
    @autoreleasepool {
        NSString* full = [[NSString alloc] initWithBytes:type.data() length:type.size() encoding:NSUTF8StringEncoding];
        if (!full.length)
            return {};
        NSString* container = [[full componentsSeparatedByString:@";"].firstObject stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet]
                                  .lowercaseString;
        if ([container isEqualToString:@"video/webm"])
            return canPlayWebm(full);
        if (![[AVURLAsset audiovisualMIMETypes] containsObject:container])
            return {};
        // HLS: AVFoundation loads the parts of a playlist itself, past the engine's loader.
        if ([container hasSuffix:@"mpegurl"])
            return {};
        if ([full rangeOfString:@"codecs" options:NSCaseInsensitiveSearch].location == NSNotFound)
            return "maybe";
        return [AVURLAsset isPlayableExtendedMIMEType:full] ? "probably" : "";
    }
}

}  // namespace webkit::platform
