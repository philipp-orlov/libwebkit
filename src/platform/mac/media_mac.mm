// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Video and audio on macOS: AVPlayer loads and plays the file, an AVPlayerItemVideoOutput gives the picture.

#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <QuartzCore/QuartzCore.h>
#import <VideoToolbox/VideoToolbox.h>

#include <cmath>
#include <limits>

#include "platform/mac/draw_mac.hpp"

namespace webkit::platform {

namespace {

class MacMediaPlayer final : public MediaPlayer
{
public:
    MacMediaPlayer(NSURL* url, NSDictionary<NSString*, NSString*>* headers)
    {
        AVURLAsset* asset = [AVURLAsset URLAssetWithURL:url options:headers.count ? @{@"AVURLAssetHTTPHeaderFieldsKey": headers} : nil];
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

std::unique_ptr<MediaPlayer> createMacMediaPlayer(const std::string& url, const std::vector<std::pair<std::string, std::string>>& headers)
{
    @autoreleasepool {
        NSURL* nsUrl = [NSURL URLWithString:[NSString stringWithUTF8String:url.c_str()]];
        NSString* scheme = nsUrl.scheme.lowercaseString;
        if (!nsUrl || !([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"] || [scheme isEqualToString:@"file"]))
            return nullptr;
        NSMutableDictionary<NSString*, NSString*>* fields = [NSMutableDictionary dictionary];
        for (const auto& [name, value] : headers)
            fields[[NSString stringWithUTF8String:name.c_str()]] = [NSString stringWithUTF8String:value.c_str()];
        return std::make_unique<MacMediaPlayer>(nsUrl, fields);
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
        if ([full rangeOfString:@"codecs" options:NSCaseInsensitiveSearch].location == NSNotFound)
            return "maybe";
        return [AVURLAsset isPlayableExtendedMIMEType:full] ? "probably" : "";
    }
}

}  // namespace webkit::platform
