// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Video and audio on macOS: AVPlayer plays the file, an AVPlayerItemVideoOutput gives the picture. AVPlayer loads a local
// file itself. For an http or https file it gets a URL of its own scheme, and the engine's loader gives it the bytes.

#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <QuartzCore/QuartzCore.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <VideoToolbox/VideoToolbox.h>

#include <cmath>
#include <limits>

#include "platform/mac/draw_mac.hpp"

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
        return std::make_unique<MacMediaPlayer>(nsUrl, [scheme isEqualToString:@"file"] ? MediaFetch() : std::move(fetch));
    }
}

std::string canPlayMacMedia(std::string_view type)
{
    @autoreleasepool {
        NSString* full = [[NSString alloc] initWithBytes:type.data() length:type.size() encoding:NSUTF8StringEncoding];
        if (!full.length)
            return {};
        NSString* container = [[full componentsSeparatedByString:@";"].firstObject stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet]
                                  .lowercaseString;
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
