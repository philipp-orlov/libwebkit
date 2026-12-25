// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The graph of Web Audio (WEBKIT_WITH_WEB_AUDIO). The main thread changes it, and the audio thread renders it in blocks
// of 128 frames; one lock guards all of it. An offline graph renders on the main thread.

#pragma once

#include <atomic>
#include <complex>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "webkit/platform.hpp"

namespace webkit::audio {

constexpr int kBlock = 128;
constexpr int kMaxChannels = 32;

using platform::AudioSamples;
using SamplesRef = std::shared_ptr<const AudioSamples>;

/// A transform with 2^n points, in place. The inverse one is not scaled.
class Fft
{
public:
    explicit Fft(int size);
    void run(std::complex<float>* data, bool inverse) const;
    int size() const { return size_; }

private:
    int size_;
    std::vector<std::complex<float>> turns_;
    std::vector<int> order_;
};

/// The sound of one connection for a block: the samples of channel c begin at c * kBlock.
struct Bus
{
    int channels = 1;
    bool silent = true;  ///< all samples are 0
    std::vector<float> samples = std::vector<float>(kBlock);

    float* at(int channel) { return samples.data() + channel * kBlock; }
    const float* at(int channel) const { return samples.data() + channel * kBlock; }
    void clear(int count);
    /// Adds `from`, with the channels mixed to those of this bus.
    void add(const Bus& from, bool speakers);
};

struct SoundNode;

struct Link
{
    SoundNode* from;
    int output;
    bool operator==(const Link&) const = default;
};

/// An AudioParam: its value, the events of its automation, and the sound that goes to it.
struct Param
{
    enum class Kind { Set, Linear, Exponential, Target, Curve };
    struct Event
    {
        Kind kind;
        double time;
        float value = 0;
        double constant = 0;  ///< of Target; the duration of Curve
        std::vector<float> curve;
        double cut = 1e300;  ///< the curve ends here
        bool started = false;
        double fromTime = 0;  ///< where a ramp or a target begins
        float fromValue = 0;
    };

    float value = 0, low = -3.4028235e38f, high = 3.4028235e38f;
    bool audioRate = true;
    std::vector<Event> events;
    std::vector<Link> inputs;
    float out[kBlock];
    bool constant = true;  ///< `out` has one value

    void insert(Event event, double now);
    void cancel(double time);
    void hold(double time, double now);
    void set(float value, double now);
    void compute(double time, double rate);

private:
    float next(double time);
    double lastTime_ = 0;  ///< of the last event that is over
    float lastValue_ = 0;
    bool any_ = false;     ///< there was an event
};

/// The wave of an oscillator: tables with fewer and fewer partials.
struct Wave
{
    static constexpr int kSize = 4096;
    std::vector<std::vector<float>> tables;  ///< [i]: at most kSize / 2 >> i partials
    static std::shared_ptr<const Wave> make(const std::vector<float>& real, const std::vector<float>& imag, bool normalize);
    static std::shared_ptr<const Wave> standard(int type);  ///< 0 sine, 1 square, 2 sawtooth, 3 triangle
};

enum class NodeKind {
    Destination, Gain, Delay, Buffer, Oscillator, Constant, Biquad, Iir, StereoPanner, Panner, Compressor, Analyser, Shaper,
    Convolver, Splitter, Merger, Script, Listener, Stream, Tap
};

class Graph;

struct SoundNode
{
    NodeKind kind;
    int id = 0;
    int channelCount = 2;
    int channelMode = 0;  ///< 0 max, 1 clamped-max, 2 explicit
    bool speakers = true;
    std::vector<std::vector<Link>> inputs;
    std::vector<Bus> outputs;
    std::vector<Param> params;
    bool held = true;    ///< the script has it
    int quiet = 0;       ///< the blocks without sound at its outputs
    int tail = 0;        ///< the blocks that sound can stay in it
    bool looped = false; ///< a delay in a cycle: it reads before it writes
    int state = 0;       ///< of the order: 0 new, 1 open, 2 done

    virtual ~SoundNode() = default;
    virtual void run(Graph& graph) = 0;
    /// A source that plays, or will.
    virtual bool active() const { return false; }
    Bus& mix(std::size_t input);

private:
    std::vector<Bus> mixed_;
};

/// A node that starts and stops.
struct Source : SoundNode
{
    double startTime = -1, stopTime = 1e300;
    bool ended = false;
    bool active() const override { return startTime >= 0 && !ended; }
    /// The frames [from, to) of this block that sound.
    bool range(Graph& graph, int& from, int& to);
    void finish(Graph& graph);
};

struct BufferNode final : Source
{
    SamplesRef buffer;
    bool loop = false, begun = false;
    double loopStart = 0, loopEnd = 0, offset = 0, duration = 1e300;
    double position = 0, played = 0;
    void run(Graph& graph) override;
};

struct GainNode final : SoundNode
{
    void run(Graph& graph) override;
};
/// The destination, and the listener.
struct SumNode final : SoundNode
{
    void run(Graph& graph) override;
};
struct ConstantNode final : Source
{
    void run(Graph& graph) override;
};
struct StereoPannerNode final : SoundNode
{
    void run(Graph& graph) override;
};
struct SplitterNode final : SoundNode
{
    void run(Graph& graph) override;
};
struct MergerNode final : SoundNode
{
    void run(Graph& graph) override;
};

struct DelayNode final : SoundNode
{
    double longest = 1;
    std::vector<std::vector<float>> rings;
    std::size_t length = 0, at = 0;
    void run(Graph& graph) override;
    void write();
    void read(double rate);
};

struct AnalyserNode final : SoundNode
{
    static constexpr int kKept = 32768;
    int size = 2048;
    double low = -100, high = -30, smoothing = 0.8;
    std::vector<float> ring = std::vector<float>(kKept);
    int at = 0;
    std::uint64_t frames = 0, seen = ~std::uint64_t(0);
    std::vector<float> smooth;
    void run(Graph& graph) override;
    void wave(float* out, int count) const;
    /// The levels in dB.
    void spectrum(std::vector<float>& out);
};

struct BiquadNode final : SoundNode
{
    int type = 0;  ///< lowpass, highpass, bandpass, lowshelf, highshelf, peaking, notch, allpass
    double memory[kMaxChannels][4] = {};
    void run(Graph& graph) override;
    static void coefficients(int type, double frequency, double detune, double q, double gain, double rate, double out[5]);
    void response(const float* hertz, float* magnitude, float* phase, int count, double rate) const;
};

struct IirNode final : SoundNode
{
    std::vector<double> forward, back;
    std::vector<std::vector<double>> memory;
    void run(Graph& graph) override;
};

struct OscillatorNode final : Source
{
    std::shared_ptr<const Wave> wave = Wave::standard(0);
    double phase = 0;
    void run(Graph& graph) override;
};

struct ShaperNode final : SoundNode
{
    std::vector<float> curve;
    void run(Graph& graph) override;
};

struct PannerNode final : SoundNode
{
    int distanceModel = 1;  ///< linear, inverse, exponential
    double refDistance = 1, maxDistance = 10000, rolloff = 1, coneInner = 360, coneOuter = 360, coneOuterGain = 0;
    float last[4] = {-1, 0, 0, 0};
    void run(Graph& graph) override;
};

struct CompressorNode final : SoundNode
{
    float reduction = 0;
    double gain = 1;
    std::vector<float> delay;
    int at = 0;
    void run(Graph& graph) override;
};

struct ConvolverNode final : SoundNode
{
    struct Part;  ///< one channel of the input with one channel of the response
    std::vector<std::shared_ptr<Part>> parts;
    int responseChannels = 0;
    void set(const AudioSamples* response, bool normalize, double rate);
    void run(Graph& graph) override;
};

/// A ScriptProcessorNode: the script of the main thread gets a block and gives one.
struct ScriptNode final : SoundNode
{
    int size = 1024, inChannels = 2, outChannels = 2;
    std::vector<float> in, out;  ///< channel after channel
    std::vector<std::vector<float>> ready;
    int at = 0;
    void run(Graph& graph) override;
};

/// Sound from outside (a microphone or a peer): stereo, 48000 frames in a second.
struct StreamNode final : SoundNode
{
    std::shared_ptr<class SoundQueue> queue;
    double at = 1;                            ///< between `last` and the next frame, for a graph with another rate
    float last[2] = {0, 0}, next[2] = {0, 0};
    void run(Graph& graph) override;
    bool active() const override { return queue != nullptr; }
};

/// The sound that comes in goes out of the graph (MediaStreamAudioDestinationNode).
struct TapNode final : SoundNode
{
    std::function<void(const float* stereo, int frames)> sink;
    std::weak_ptr<void> feed;  ///< a script still has what the sink fills
    void run(Graph& graph) override;
    bool active() const override { return !feed.expired(); }
};

/// Frames that go from one thread to another. When the reader is late, the oldest ones go.
class SoundQueue
{
public:
    void push(const float* stereo, int frames);
    int pull(float* stereo, int frames);  ///< the frames that were there
    std::shared_ptr<void> from;           ///< what pushes
private:
    std::mutex mutex_;
    std::vector<float> data_;
};

struct GraphEvent
{
    enum Kind { Ended, Script, Sound } kind;
    int node = 0;
    double time = 0;
    bool on = false;                  ///< of Sound
    std::vector<float> samples = {};  ///< of Script
};

class Graph
{
public:
    Graph(double rate, int channels);
    ~Graph();

    const double rate;
    std::recursive_mutex mutex;  ///< for all members below; render() takes it (recursive: the script of an offline graph)
    std::map<int, std::unique_ptr<SoundNode>> nodes;
    SoundNode* destination = nullptr;
    SoundNode* listener = nullptr;
    /// Gets what the graph has to say, on the thread that renders and with the lock.
    std::function<void(GraphEvent&&)> notify;
    /// An offline script node runs here at once: takes the input, gives the output.
    std::function<std::vector<float>(int node, double time, std::vector<float>&& input)> runScript;
    bool offline = false;

    SoundNode* add(NodeKind kind, int inputs, int outputs);
    void connect(SoundNode* from, int output, SoundNode* to, int input);
    void connect(SoundNode* from, int output, Param& to);
    /// output, input, param: -1 for all. True when there was a connection.
    bool disconnect(SoundNode* from, int output, SoundNode* to, int input, int param);

    double time() const { return double(frame_.load()) / rate; }
    std::int64_t frame() const { return frame_.load(); }
    /// One block of the destination.
    const Bus& renderBlock();
    /// `frames` interleaved stereo frames, for a device.
    void render(float* stereo, int frames);

private:
    void order();
    void clean();

    std::atomic<std::int64_t> frame_{0};
    std::vector<SoundNode*> order_;
    bool dirty_ = true;
    int nextId_ = 0;
    int sinceClean_ = 0;
    std::vector<float> rest_;
    bool loud_ = false;
    int quietBlocks_ = 0;
};

/// The thread that renders a graph to the device of the platform. Without a device the time goes on without sound.
class Player
{
public:
    Player(platform::Platform& platform, std::shared_ptr<Graph> graph);
    ~Player();
    /// The platform has an output, and the sound goes there.
    bool hasDevice() const { return device_; }

private:
    std::atomic<bool> device_{false};
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

/// The samples of a WAV file; null for another file.
std::shared_ptr<AudioSamples> readWav(const std::string& bytes);
/// The same sound at another rate.
std::shared_ptr<AudioSamples> resample(std::shared_ptr<AudioSamples> samples, double rate);

}  // namespace webkit::audio
