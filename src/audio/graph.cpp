// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "audio/graph.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace webkit::audio {

// ------------------------------------------------------------------------------------------------- buses ---

void Bus::clear(int count)
{
    channels = count;
    samples.assign(std::size_t(count) * kBlock, 0.0f);
    silent = true;
}

void Bus::add(const Bus& from, bool speakers)
{
    if (from.silent)
        return;
    silent = false;
    const auto sum = [&](int to, int source, float gain = 1) {
        float* out = at(to);
        const float* in = from.at(source);
        for (int i = 0; i < kBlock; ++i)
            out[i] += in[i] * gain;
    };
    const int in = from.channels, out = channels;
    constexpr float kHalf = 0.70710678f;
    const auto layout = [](int n) { return n == 1 || n == 2 || n == 4 || n == 6; };
    if (in == out || !speakers || !layout(in) || !layout(out)) {
        for (int c = 0; c < std::min(in, out); ++c)
            sum(c, c);
    } else if (in == 1) {
        if (out == 6) {
            sum(2, 0);
        } else {
            sum(0, 0);
            sum(1, 0);
        }
    } else if (in == 2 && out > 2) {
        sum(0, 0);
        sum(1, 1);
    } else if (in == 4 && out == 6) {
        sum(0, 0);
        sum(1, 1);
        sum(4, 2);
        sum(5, 3);
    } else if (out == 1) {
        if (in == 6) {
            sum(0, 0, kHalf);
            sum(0, 1, kHalf);
            sum(0, 2);
            sum(0, 4, 0.5f);
            sum(0, 5, 0.5f);
        } else {
            for (int c = 0; c < in; ++c)
                sum(0, c, 1.0f / float(in));
        }
    } else if (in == 4) {  // to stereo
        sum(0, 0, 0.5f);
        sum(0, 2, 0.5f);
        sum(1, 1, 0.5f);
        sum(1, 3, 0.5f);
    } else if (out == 2) {
        for (int side = 0; side < 2; ++side) {
            sum(side, side);
            sum(side, 2, kHalf);
            sum(side, 4 + side, kHalf);
        }
    } else {  // 6 to 4
        for (int side = 0; side < 2; ++side) {
            sum(side, side);
            sum(side, 2, kHalf);
            sum(2 + side, 4 + side);
        }
    }
}

// ------------------------------------------------------------------------------------------------ params ---

void Param::set(float v, double now)
{
    if (!events.empty()) {
        insert({Kind::Set, now, v}, now);
        return;
    }
    value = lastValue_ = std::clamp(v, low, high);
    lastTime_ = now;
    any_ = true;
}

void Param::insert(Event event, double now)
{
    if (!any_) {
        any_ = true;
        lastTime_ = now;
        lastValue_ = value;
    }
    auto at = std::upper_bound(events.begin(), events.end(), event.time, [](double t, const Event& e) { return t < e.time; });
    events.insert(at, std::move(event));
}

void Param::cancel(double time)
{
    std::erase_if(events, [&](const Event& e) { return e.time >= time || (e.kind == Kind::Curve && e.time + e.constant > time); });
}

void Param::hold(double time, double now)
{
    // (The value at `time`: a copy goes there.)
    Param later = *this;
    for (double t = std::max(now, 0.0); t < time; t += 0.05)
        later.next(t);
    const float held = later.next(time);
    const auto first = std::find_if(events.begin(), events.end(), [&](const Event& e) { return e.time > time; });
    const bool ramp = first != events.end() && (first->kind == Kind::Linear || first->kind == Kind::Exponential);
    Event end = ramp ? *first : Event{Kind::Set, time};
    events.erase(first, events.end());
    for (Event& e : events)
        if (e.kind == Kind::Curve && e.time + e.constant > time)
            e.cut = time;
    end.time = time;
    end.value = held;
    insert(std::move(end), now);
}

float Param::next(double t)
{
    while (!events.empty()) {
        Event& e = events.front();
        const auto over = [&](double time) {
            lastValue_ = value;
            lastTime_ = time;
            events.erase(events.begin());
        };
        if (e.kind == Kind::Linear || e.kind == Kind::Exponential) {
            if (!e.started) {
                e.started = true;
                e.fromTime = lastTime_;
                e.fromValue = lastValue_;
            }
            if (t >= e.time) {
                value = e.value;
                over(e.time);
                continue;
            }
            const double part = e.time > e.fromTime ? std::max(0.0, (t - e.fromTime) / (e.time - e.fromTime)) : 1;
            if (e.kind == Kind::Linear)
                value = float(e.fromValue + (double(e.value) - e.fromValue) * part);
            else
                value = e.fromValue * e.value > 0 ? float(e.fromValue * std::pow(double(e.value) / e.fromValue, part)) : e.fromValue;
            return value;
        }
        if (t < e.time)
            return value;
        if (e.kind == Kind::Set) {
            value = e.value;
            over(e.time);
            continue;
        }
        if (e.kind == Kind::Curve) {
            const double end = std::min(e.time + e.constant, e.cut);
            const double place = (std::min(t, end) - e.time) / e.constant * double(e.curve.size() - 1);
            const std::size_t k = std::min(std::size_t(std::max(place, 0.0)), e.curve.size() - 2);
            value = float(e.curve[k] + (double(e.curve[k + 1]) - e.curve[k]) * std::min(place - double(k), 1.0));
            if (t < end)
                return value;
            over(end);
            continue;
        }
        if (!e.started) {
            e.started = true;
            e.fromValue = value;
            e.fromTime = e.time;
        }
        const Event* then = events.size() > 1 ? &events[1] : nullptr;
        const bool ramp = then && (then->kind == Kind::Linear || then->kind == Kind::Exponential);
        const bool ends = then && (ramp || then->time <= t);
        const double when = ends && !ramp ? std::max(then->time, e.time) : t;
        value = e.constant > 0 ? float(e.value + (double(e.fromValue) - e.value) * std::exp(-(when - e.fromTime) / e.constant)) : e.value;
        if (ends) {
            over(when);
            continue;
        }
        if (!then && std::abs(value - e.value) <= 1e-7f * std::max(1e-3f, std::abs(e.value))) {
            value = e.value;
            over(t);
        }
        return value;
    }
    return value;
}

void Param::compute(double time, double rate)
{
    const bool still = events.empty() || (events[0].kind != Kind::Linear && events[0].kind != Kind::Exponential && events[0].time > time + kBlock / rate);
    const auto limit = [&](float v) { return v >= low && v <= high ? v : v > high ? high : low; };
    constant = true;
    if (still || !audioRate) {
        std::fill(out, out + kBlock, limit(still ? value : next(time)));
    } else {
        constant = false;
        for (int i = 0; i < kBlock; ++i)
            out[i] = limit(next(time + i / rate));
    }
    if (inputs.empty())
        return;
    Bus sum;
    sum.clear(1);
    for (const Link& l : inputs)
        sum.add(l.from->outputs[std::size_t(l.output)], true);
    if (sum.silent)
        return;
    constant = !audioRate;
    for (int i = 0; i < kBlock; ++i)
        out[i] = limit(out[i] + sum.samples[audioRate ? std::size_t(i) : 0]);
}

// ------------------------------------------------------------------------------------------------- nodes ---

Bus& SoundNode::mix(std::size_t input)
{
    if (mixed_.size() < inputs.size())
        mixed_.resize(inputs.size());
    Bus& bus = mixed_[input];
    int count = 1;
    for (const Link& l : inputs[input])
        count = std::max(count, l.from->outputs[std::size_t(l.output)].channels);
    count = channelMode == 2 ? channelCount : channelMode == 1 ? std::min(count, channelCount) : count;
    bus.clear(count);
    for (const Link& l : inputs[input])
        bus.add(l.from->outputs[std::size_t(l.output)], speakers);
    return bus;
}

bool Source::range(Graph& graph, int& from, int& to)
{
    outputs[0].clear(outputs[0].channels);
    if (!active())
        return false;
    const double now = double(graph.frame());
    const double start = std::round(startTime * graph.rate), stop = stopTime > 1e200 ? 1e300 : std::round(stopTime * graph.rate);
    from = int(std::clamp(start - now, 0.0, double(kBlock)));
    to = int(std::clamp(stop - now, 0.0, double(kBlock)));
    if (to < kBlock && to <= from && start < now + kBlock) {
        finish(graph);
        return false;
    }
    return from < to;
}

void Source::finish(Graph& graph)
{
    if (ended)
        return;
    ended = true;
    if (graph.notify)
        graph.notify({GraphEvent::Ended, id});
}

void SumNode::run(Graph&)
{
    outputs[0] = mix(0);
}

void GainNode::run(Graph&)
{
    Bus& in = mix(0);
    Bus& out = outputs[0];
    const Param& gain = params[0];
    if (in.silent || (gain.constant && gain.out[0] == 0)) {
        out.clear(in.channels);
        return;
    }
    std::swap(out, in);
    for (int c = 0; c < out.channels; ++c)
        for (int i = 0; i < kBlock; ++i)
            out.at(c)[i] *= gain.out[i];
}

void ConstantNode::run(Graph& graph)
{
    int from, to;
    if (!range(graph, from, to))
        return;
    for (int i = from; i < to; ++i)
        outputs[0].samples[std::size_t(i)] = params[0].out[i];
    outputs[0].silent = false;
    if (to < kBlock)
        finish(graph);
}

void DelayNode::write()
{
    Bus& in = mix(0);
    if (rings.size() < std::size_t(in.channels) && !in.silent)
        rings.resize(std::size_t(in.channels), std::vector<float>(length));
    for (std::size_t c = 0; c < rings.size(); ++c)
        for (int i = 0; i < kBlock; ++i)
            rings[c][(at + std::size_t(i)) % length] = int(c) < in.channels ? in.at(int(c))[i] : in.channels == 1 ? in.samples[std::size_t(i)] : 0;
    if (looped)
        at = (at + kBlock) % length;
}

void DelayNode::read(double rate)
{
    outputs[0].clear(std::max<int>(1, int(rings.size())));
    const Param& delay = params[0];
    for (std::size_t c = 0; c < rings.size(); ++c) {
        float* out = outputs[0].at(int(c));
        for (int i = 0; i < kBlock; ++i) {
            const double back = std::clamp(double(delay.out[i]) * rate, looped ? double(kBlock) : 0.0, double(length - 2 * kBlock));
            const double place = double(at + length + std::size_t(i)) - back;
            const std::size_t k = std::size_t(place);
            const float part = float(place - double(k)), a = rings[c][k % length];
            out[i] = part == 0 ? a : a + (rings[c][(k + 1) % length] - a) * part;
        }
    }
    outputs[0].silent = rings.empty();
}

void DelayNode::run(Graph& graph)
{
    if (length == 0) {
        length = std::size_t(std::ceil(longest * graph.rate)) + 3 * kBlock;
        tail = int(length / kBlock) + 1;
    }
    if (looped) {  // (the graph writes at the end of the block)
        read(graph.rate);
        return;
    }
    write();
    read(graph.rate);
    at = (at + kBlock) % length;
}

void BufferNode::run(Graph& graph)
{
    int from, to;
    if (!range(graph, from, to))
        return;
    if (!buffer || buffer->frames() == 0) {
        if (startTime >= 0)
            finish(graph);
        return;
    }
    const double frames = double(buffer->frames()), ratio = buffer->rate / graph.rate;
    const double step = ratio * params[0].out[0] * std::exp2(params[1].out[0] / 1200.0);
    double first = 0, last = frames;
    if (loop && loopStart >= 0 && loopEnd > 0 && loopStart < loopEnd) {
        first = std::min(loopStart * buffer->rate, frames);
        last = std::min(loopEnd * buffer->rate, frames);
        if (first >= last)
            first = 0, last = frames;
    }
    if (!begun) {
        begun = true;
        position = std::clamp(offset * buffer->rate, 0.0, frames);
        if (loop && step >= 0)
            position = std::min(position, last);
    }
    Bus& out = outputs[0];
    out.clear(int(buffer->channels.size()));
    out.silent = false;
    const double most = duration * buffer->rate;
    bool done = false;
    const auto count = buffer->frames();
    for (int i = from; i < to; ++i) {
        if (played >= most) {
            done = true;
            break;
        }
        if (loop) {
            const double size = last - first;
            if (position >= last)
                position = first + std::fmod(position - first, size);
            else if (position < first && step < 0)
                position = last - std::fmod(first - position, size);
        } else if (position >= frames || position < 0) {
            done = true;
            break;
        }
        const std::size_t k = std::min(std::size_t(position), count - 1);
        const float part = float(position - double(k));
        std::size_t next = k + 1;
        if (loop && double(next) >= last)
            next = std::size_t(first);
        else if (next >= count)
            next = k;
        for (int c = 0; c < out.channels; ++c) {
            const std::vector<float>& in = buffer->channels[std::size_t(c)];
            out.at(c)[i] = part == 0 ? in[k] : in[k] + (in[next] - in[k]) * part;
        }
        position += step;
        played += std::abs(step);
    }
    if (done || to < kBlock || (!loop && (position >= frames || position < 0)) || played >= most)
        finish(graph);
}

void OscillatorNode::run(Graph& graph)
{
    int from, to;
    if (!range(graph, from, to))
        return;
    Bus& out = outputs[0];
    out.silent = false;
    const Param &frequency = params[0], &detune = params[1];
    const double nyquist = graph.rate / 2;
    double bend = std::exp2(detune.out[0] / 1200.0);
    for (int i = from; i < to; ++i) {
        if (!detune.constant)
            bend = std::exp2(detune.out[i] / 1200.0);
        const double hertz = frequency.out[i] * bend, f = std::abs(hertz);
        if (f < nyquist) {
            // (The table with the most partials below the limit.)
            std::size_t level = 0;
            for (double partials = Wave::kSize / 2.0; level + 1 < wave->tables.size() && partials * f >= nyquist; partials /= 2)
                ++level;
            const std::vector<float>& table = wave->tables[level];
            const double place = phase * Wave::kSize;
            const std::size_t k = std::size_t(place);
            const float a = table[k & (Wave::kSize - 1)], b = table[(k + 1) & (Wave::kSize - 1)];
            out.samples[std::size_t(i)] = a + (b - a) * float(place - double(k));
        }
        phase += hertz / graph.rate;
        phase -= std::floor(phase);
    }
    if (to < kBlock)
        finish(graph);
}

std::shared_ptr<const Wave> Wave::make(const std::vector<float>& real, const std::vector<float>& imag, bool normalize)
{
    static const Fft fft(kSize);
    auto wave = std::make_shared<Wave>();
    float scale = 1;
    const std::size_t count = std::min(real.size(), imag.size());
    for (std::size_t partials = kSize / 2; partials >= 1; partials /= 2) {
        std::vector<std::complex<float>> data(kSize);
        for (std::size_t k = 1; k < count && k < std::size_t(kSize / 2) && k <= partials; ++k)
            data[k] = {real[k], -imag[k]};
        fft.run(data.data(), true);
        std::vector<float> table(kSize);
        for (std::size_t i = 0; i < table.size(); ++i)
            table[i] = data[i].real();
        if (partials == kSize / 2 && normalize) {
            float most = 0;
            for (float v : table)
                most = std::max(most, std::abs(v));
            scale = most > 0 ? 1 / most : 1;
        }
        for (float& v : table)
            v *= scale;
        wave->tables.push_back(std::move(table));
    }
    return wave;
}

std::shared_ptr<const Wave> Wave::standard(int type)
{
    static std::shared_ptr<const Wave> waves[4];  // (made on the main thread)
    static std::mutex mutex;
    std::lock_guard<std::mutex> lock(mutex);
    std::shared_ptr<const Wave>& wave = waves[type & 3];
    if (!wave) {
        constexpr double kPi = 3.14159265358979323846;
        std::vector<float> real(kSize / 2), imag(kSize / 2);
        for (int k = 1; k < kSize / 2; ++k) {
            const double w = kPi * k;
            imag[std::size_t(k)] = float(type == 0 ? k == 1 : type == 1 ? (k % 2 ? 4 / w : 0) : type == 2 ? (k % 2 ? 2 : -2) / w
                                                                                              : (k % 2 ? 8 / (w * w) * (k % 4 == 1 ? 1 : -1) : 0));
        }
        wave = make(real, imag, true);
    }
    return wave;
}

// ----------------------------------------------------------------------------------------------- filters ---

void BiquadNode::coefficients(int type, double frequency, double detune, double q, double gain, double rate, double out[5])
{
    constexpr double kPi = 3.14159265358979323846;
    const double f = std::clamp(frequency * std::exp2(detune / 1200), 0.0, rate / 2);
    const double w = 2 * kPi * f / rate, A = std::pow(10, gain / 40), c = std::cos(w), s = std::sin(w);
    const double alpha = s / (2 * std::max(q, 1e-4)), alphaDb = s / (2 * std::pow(10, q / 20)), shelf = s / 2 * std::sqrt(2.0);
    double b0 = 1, b1 = 0, b2 = 0, a0 = 1, a1 = 0, a2 = 0;
    switch (type) {
    case 0: b0 = b2 = (1 - c) / 2, b1 = 1 - c, a0 = 1 + alphaDb, a1 = -2 * c, a2 = 1 - alphaDb; break;
    case 1: b0 = b2 = (1 + c) / 2, b1 = -(1 + c), a0 = 1 + alphaDb, a1 = -2 * c, a2 = 1 - alphaDb; break;
    case 2: b0 = alpha, b2 = -alpha, a0 = 1 + alpha, a1 = -2 * c, a2 = 1 - alpha; break;
    case 3:
    case 4: {
        const double k = type == 3 ? 1 : -1, r = 2 * shelf * std::sqrt(A);
        b0 = A * ((A + 1) - k * (A - 1) * c + r);
        b1 = 2 * k * A * ((A - 1) - k * (A + 1) * c);
        b2 = A * ((A + 1) - k * (A - 1) * c - r);
        a0 = (A + 1) + k * (A - 1) * c + r;
        a1 = -2 * k * ((A - 1) + k * (A + 1) * c);
        a2 = (A + 1) + k * (A - 1) * c - r;
        break;
    }
    case 5: b0 = 1 + alpha * A, b1 = a1 = -2 * c, b2 = 1 - alpha * A, a0 = 1 + alpha / A, a2 = 1 - alpha / A; break;
    case 6: b0 = b2 = 1, b1 = a1 = -2 * c, a0 = 1 + alpha, a2 = 1 - alpha; break;
    default: b0 = a2 = 1 - alpha, b1 = a1 = -2 * c, b2 = a0 = 1 + alpha;
    }
    const double values[] = {b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0};
    std::copy(values, values + 5, out);
}

void BiquadNode::run(Graph& graph)
{
    Bus& in = mix(0);
    Bus& out = outputs[0];
    tail = 200;
    if (in.silent && quiet > tail) {
        out.clear(in.channels);
        return;
    }
    out.clear(in.channels);
    double k[kBlock][5];
    const bool still = params[0].constant && params[1].constant && params[2].constant && params[3].constant;
    for (int i = 0; i < (still ? 1 : kBlock); ++i)
        coefficients(type, params[0].out[i], params[1].out[i], params[2].out[i], params[3].out[i], graph.rate, k[i]);
    float most = 0;
    for (int c = 0; c < in.channels; ++c) {
        double* m = memory[c];
        for (int i = 0; i < kBlock; ++i) {
            const double* q = k[still ? 0 : i];
            const double x = in.at(c)[i];
            double y = q[0] * x + q[1] * m[0] + q[2] * m[1] - q[3] * m[2] - q[4] * m[3];
            if (!(std::abs(y) < 1e15))
                y = 0;
            m[1] = m[0], m[0] = x, m[3] = m[2], m[2] = std::abs(y) < 1e-30 ? 0 : y;
            out.at(c)[i] = float(y);
            most = std::max(most, std::abs(float(y)));
        }
    }
    out.silent = in.silent && most < 1e-8f;
}

void BiquadNode::response(const float* hertz, float* magnitude, float* phase, int count, double rate) const
{
    double k[5];
    coefficients(type, params[0].value, params[1].value, params[2].value, params[3].value, rate, k);
    for (int i = 0; i < count; ++i) {
        if (!(hertz[i] >= 0 && hertz[i] <= rate / 2)) {
            magnitude[i] = phase[i] = std::nanf("");
            continue;
        }
        const std::complex<double> z = std::polar(1.0, -2 * 3.14159265358979323846 * hertz[i] / rate);
        const std::complex<double> h = (k[0] + k[1] * z + k[2] * z * z) / (1.0 + k[3] * z + k[4] * z * z);
        magnitude[i] = float(std::abs(h));
        phase[i] = float(std::arg(h));
    }
}

void IirNode::run(Graph&)
{
    Bus& in = mix(0);
    Bus& out = outputs[0];
    tail = 400;
    out.clear(in.channels);
    if (in.silent && quiet > tail)
        return;
    const std::size_t size = std::max(forward.size(), back.size());
    if (memory.size() < std::size_t(in.channels))
        memory.resize(std::size_t(in.channels), std::vector<double>(size));
    float most = 0;
    for (int c = 0; c < in.channels; ++c) {
        std::vector<double>& m = memory[std::size_t(c)];
        for (int i = 0; i < kBlock; ++i) {
            const double x = in.at(c)[i];
            double y = forward[0] * x + m[0];
            if (!(std::abs(y) < 1e15))
                y = 0;
            for (std::size_t k = 1; k < size; ++k)
                m[k - 1] = (k + 1 < size ? m[k] : 0) + (k < forward.size() ? forward[k] * x : 0) - (k < back.size() ? back[k] * y : 0);
            out.at(c)[i] = float(y);
            most = std::max(most, std::abs(float(y)));
        }
    }
    out.silent = in.silent && most < 1e-8f;
}

void ShaperNode::run(Graph&)
{
    Bus& in = mix(0);
    Bus& out = outputs[0];
    std::swap(out, in);
    if (curve.empty())
        return;
    const float last = float(curve.size() - 1);
    float most = 0;
    for (float& v : out.samples) {
        const float place = std::clamp((v + 1) * 0.5f * last, 0.0f, last);
        const std::size_t k = std::size_t(place), next = std::min(k + 1, curve.size() - 1);
        v = curve[k] + (curve[next] - curve[k]) * (place - float(k));
        most = std::max(most, std::abs(v));
    }
    out.silent = most == 0;
}

// ------------------------------------------------------------------------------------------------ places ---

void StereoPannerNode::run(Graph&)
{
    Bus& in = mix(0);
    Bus& out = outputs[0];
    out.clear(2);
    if (in.silent)
        return;
    out.silent = false;
    constexpr float kQuarter = 1.57079632679f;
    float left = 0, right = 0, before = 2;
    for (int i = 0; i < kBlock; ++i) {
        const float pan = params[0].out[i];
        if (pan != before) {
            const float x = in.channels == 1 ? (pan + 1) / 2 : pan <= 0 ? pan + 1 : pan;
            left = std::cos(x * kQuarter), right = std::sin(x * kQuarter);
            before = pan;
        }
        if (in.channels == 1) {
            out.at(0)[i] = in.at(0)[i] * left;
            out.at(1)[i] = in.at(0)[i] * right;
        } else if (pan <= 0) {
            out.at(0)[i] = in.at(0)[i] + in.at(1)[i] * left;
            out.at(1)[i] = in.at(1)[i] * right;
        } else {
            out.at(0)[i] = in.at(0)[i] * left;
            out.at(1)[i] = in.at(1)[i] + in.at(0)[i] * right;
        }
    }
}

namespace {

struct Vec
{
    double x, y, z;
    Vec operator-(const Vec& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vec operator*(double k) const { return {x * k, y * k, z * k}; }
    double dot(const Vec& o) const { return x * o.x + y * o.y + z * o.z; }
    Vec cross(const Vec& o) const { return {y * o.z - z * o.y, z * o.x - x * o.z, x * o.y - y * o.x}; }
    double length() const { return std::sqrt(dot(*this)); }
    Vec unit() const
    {
        const double n = length();
        return n > 0 ? *this * (1 / n) : Vec{0, 0, 0};
    }
};
Vec vec(const std::vector<Param>& p, std::size_t at) { return {p[at].out[0], p[at + 1].out[0], p[at + 2].out[0]}; }
double degrees(double cosine) { return std::acos(std::clamp(cosine, -1.0, 1.0)) * 180 / 3.14159265358979323846; }

}  // namespace

void PannerNode::run(Graph& graph)
{
    Bus& in = mix(0);
    Bus& out = outputs[0];
    out.clear(2);
    const std::vector<Param>& ears = graph.listener->params;
    const Vec source = vec(params, 0), facing = vec(params, 3), listener = vec(ears, 0), forward = vec(ears, 3), up = vec(ears, 6);
    const Vec way = source - listener;
    const double distance = way.length();

    double azimuth = 0;
    const Vec right = forward.cross(up).unit();
    if (distance > 0 && right.length() > 0) {
        const Vec unit = way.unit(), ahead = forward.unit(), above = right.cross(ahead);
        const Vec flat = (unit - above * unit.dot(above)).unit();
        azimuth = degrees(flat.dot(right));
        if (flat.dot(ahead) < 0)
            azimuth = 360 - azimuth;
        azimuth = azimuth <= 270 ? 90 - azimuth : 450 - azimuth;
    }
    azimuth = std::clamp(azimuth, -180.0, 180.0);
    azimuth = azimuth < -90 ? -180 - azimuth : azimuth > 90 ? 180 - azimuth : azimuth;

    double gain = 1;
    const double nearest = std::min(refDistance, maxDistance), farthest = std::max(refDistance, maxDistance);
    if (distanceModel == 0)
        gain = nearest == farthest ? 1 - std::min(rolloff, 1.0) : 1 - std::min(rolloff, 1.0) * (std::clamp(distance, nearest, farthest) - nearest) / (farthest - nearest);
    else if (refDistance <= 0)
        gain = 0;
    else if (distanceModel == 1)
        gain = refDistance / (refDistance + rolloff * (std::max(distance, refDistance) - refDistance));
    else
        gain = std::pow(std::max(distance, refDistance) / refDistance, -rolloff);
    if (facing.length() > 0 && (coneInner < 360 || coneOuter < 360) && distance > 0) {
        const double angle = degrees((listener - source).unit().dot(facing.unit()));
        const double inner = std::abs(coneInner) / 2, outer = std::abs(coneOuter) / 2;
        if (angle >= outer && angle > inner)
            gain *= coneOuterGain;
        else if (angle > inner)
            gain *= 1 + (coneOuterGain - 1) * (angle - inner) / (outer - inner);
    }

    const double x = (in.channels == 1 ? (azimuth + 90) / 180 : azimuth <= 0 ? (azimuth + 90) / 90 : azimuth / 90) * 1.57079632679489661923;
    const float l = float(std::cos(x) * gain), r = float(std::sin(x) * gain), g = float(gain);
    // (From two channels: the gains of left to left, right to left, left to right and right to right.)
    const float to[4] = {in.channels == 1 ? l : azimuth <= 0 ? g : l, in.channels == 1 ? 0 : azimuth <= 0 ? l : 0,
                         in.channels == 1 ? r : azimuth <= 0 ? 0 : r, in.channels == 1 ? 0 : azimuth <= 0 ? r : g};
    if (last[0] < 0)
        std::copy(to, to + 4, last);
    if (!in.silent) {
        out.silent = false;
        const float* a = in.at(0);
        const float* b = in.at(in.channels == 1 ? 0 : 1);
        for (int i = 0; i < kBlock; ++i) {
            const float part = float(i + 1) / kBlock;
            const auto now = [&](int k) { return last[k] + (to[k] - last[k]) * part; };
            out.at(0)[i] = a[i] * now(0) + b[i] * now(1);
            out.at(1)[i] = a[i] * now(2) + b[i] * now(3);
        }
    }
    std::copy(to, to + 4, last);
}

void SplitterNode::run(Graph&)
{
    const Bus& in = mix(0);
    for (std::size_t c = 0; c < outputs.size(); ++c) {
        outputs[c].clear(1);
        if (int(c) >= in.channels || in.silent)
            continue;
        std::copy(in.at(int(c)), in.at(int(c)) + kBlock, outputs[c].samples.begin());
        outputs[c].silent = false;
    }
}

void MergerNode::run(Graph&)
{
    Bus& out = outputs[0];
    out.clear(int(inputs.size()));
    for (std::size_t c = 0; c < inputs.size(); ++c) {
        if (inputs[c].empty())
            continue;
        const Bus& in = mix(c);
        std::copy(in.samples.begin(), in.samples.begin() + kBlock, out.at(int(c)));
        out.silent = out.silent && in.silent;
    }
}

// ------------------------------------------------------------------------------------------- the others ---

void CompressorNode::run(Graph& graph)
{
    Bus& in = mix(0);
    Bus& out = outputs[0];
    const std::size_t ahead = std::size_t(0.006 * graph.rate), channels = 2;
    if (delay.empty())
        delay.resize(ahead * channels);
    tail = int(ahead / kBlock) + 2;
    out.clear(in.channels);
    const double threshold = params[0].out[0], knee = params[1].out[0], ratio = params[2].out[0], attack = params[3].out[0], release = params[4].out[0];
    const auto curve = [&](double db) {
        if (db <= threshold)
            return db;
        const double over = db - threshold;
        return over < knee ? db + (1 / ratio - 1) * over * over / (2 * knee) : threshold + knee + (1 / ratio - 1) * knee / 2 + (over - knee) / ratio;
    };
    const double makeup = std::pow(10, -curve(0) * 0.6 / 20);
    const double fall = attack > 0 ? 1 - std::exp(-1 / (attack * graph.rate)) : 1, rise = release > 0 ? 1 - std::exp(-1 / (release * graph.rate)) : 1;
    bool sound = !in.silent;
    for (int i = 0; i < kBlock; ++i) {
        float level = 0;
        for (int c = 0; c < in.channels; ++c)
            level = std::max(level, std::abs(in.at(c)[i]));
        const double db = level > 1e-6f ? 20 * std::log10(double(level)) : -120;
        const double target = std::pow(10, (curve(db) - db) / 20);
        gain += (target - gain) * (target < gain ? fall : rise);
        for (int c = 0; c < in.channels; ++c) {
            float& kept = delay[std::size_t(at) * channels + std::size_t(c)];
            out.at(c)[i] = float(kept * gain * makeup);
            sound = sound || kept != 0;
            kept = in.at(c)[i];
        }
        at = (at + 1) % int(ahead);
    }
    reduction = float(20 * std::log10(std::max(gain, 1e-6)));
    out.silent = !sound;
}

void AnalyserNode::run(Graph&)
{
    Bus& in = mix(0);
    Bus one;
    one.clear(1);
    one.add(in, true);
    for (int i = 0; i < kBlock; ++i)
        ring[std::size_t(at + i)] = one.samples[std::size_t(i)];
    at = (at + kBlock) % kKept;
    ++frames;
    std::swap(outputs[0], in);
}

void AnalyserNode::wave(float* out, int count) const
{
    for (int i = 0; i < count; ++i)
        out[i] = ring[std::size_t((at - size + i + kKept) % kKept)];
}

void AnalyserNode::spectrum(std::vector<float>& out)
{
    const std::size_t half = std::size_t(size) / 2;
    if (seen != frames || smooth.size() != half) {
        seen = frames;
        smooth.resize(half);
        std::vector<float> samples(std::size_t(size), 0.0f);
        wave(samples.data(), size);
        std::vector<std::complex<float>> data(std::size_t(size), 0.0f);
        for (std::size_t i = 0; i < data.size(); ++i) {
            const double x = 2 * 3.14159265358979323846 * double(i) / size;
            data[i] = samples[i] * float(0.42 - 0.5 * std::cos(x) + 0.08 * std::cos(2 * x));
        }
        Fft(size).run(data.data(), false);
        for (std::size_t k = 0; k < half; ++k) {
            const double v = smoothing * smooth[k] + (1 - smoothing) * std::abs(data[k]) / size;
            smooth[k] = std::isfinite(v) ? float(v) : 0;
        }
    }
    out.resize(half);
    for (std::size_t k = 0; k < half; ++k)
        out[k] = 20 * std::log10(smooth[k]);
}

/// Convolution in two sizes: blocks of 128 frames for the first 1024 frames of the response, and of 1024 for the rest.
struct ConvolverNode::Part
{
    struct Stage
    {
        int size;
        Fft fft;
        std::vector<std::vector<std::complex<float>>> response, input;
        std::vector<float> last, block, out;
        std::size_t at = 0;
        int fill = 0;

        Stage(int n, const float* samples, std::size_t count, float scale)
            : size(n), fft(2 * n), last(std::size_t(n)), block(std::size_t(n)), out(std::size_t(n))
        {
            for (std::size_t from = 0; from < count; from += std::size_t(n)) {
                std::vector<std::complex<float>> data(std::size_t(2 * n));
                for (std::size_t i = 0; i < std::size_t(n) && from + i < count; ++i)
                    data[i] = samples[from + i] * scale / float(2 * n);
                fft.run(data.data(), false);
                data.resize(std::size_t(n) + 1);
                response.push_back(std::move(data));
            }
            input.assign(response.size(), std::vector<std::complex<float>>(std::size_t(n) + 1));
        }

        void transform()
        {
            const std::size_t n = std::size_t(size), count = response.size();
            std::vector<std::complex<float>> data(2 * n);
            for (std::size_t i = 0; i < n; ++i)
                data[i] = last[i], data[n + i] = block[i];
            fft.run(data.data(), false);
            at = (at + count - 1) % count;
            std::copy(data.begin(), data.begin() + std::ptrdiff_t(n) + 1, input[at].begin());
            std::vector<float> re(n + 1), im(n + 1);
            for (std::size_t p = 0; p < count; ++p) {
                const float* a = reinterpret_cast<const float*>(response[p].data());
                const float* b = reinterpret_cast<const float*>(input[(at + p) % count].data());
                for (std::size_t k = 0; k <= n; ++k) {
                    re[k] += a[2 * k] * b[2 * k] - a[2 * k + 1] * b[2 * k + 1];
                    im[k] += a[2 * k] * b[2 * k + 1] + a[2 * k + 1] * b[2 * k];
                }
            }
            for (std::size_t k = 0; k <= n; ++k)
                data[k] = {re[k], im[k]};
            for (std::size_t k = 1; k < n; ++k)
                data[2 * n - k] = std::conj(data[k]);
            fft.run(data.data(), true);
            for (std::size_t i = 0; i < n; ++i)
                out[i] = data[n + i].real();
            std::swap(last, block);
        }
    };
    std::vector<Stage> stages;

    Part(const std::vector<float>& samples, float scale)
    {
        const std::size_t head = std::min<std::size_t>(samples.size(), 1024);
        stages.emplace_back(kBlock, samples.data(), head, scale);
        if (samples.size() > head)
            stages.emplace_back(1024, samples.data() + head, samples.size() - head, scale);
    }

    void run(const float* in, float* out)
    {
        std::copy(in, in + kBlock, stages[0].block.begin());
        stages[0].transform();
        for (int i = 0; i < kBlock; ++i)
            out[i] += stages[0].out[std::size_t(i)];
        if (stages.size() < 2)
            return;
        // (The part of the last whole block: it begins 1024 frames after it.)
        Stage& s = stages[1];
        for (int i = 0; i < kBlock; ++i)
            out[i] += s.out[std::size_t(s.fill + i)];
        std::copy(in, in + kBlock, s.block.begin() + s.fill);
        s.fill += kBlock;
        if (s.fill == s.size) {
            s.fill = 0;
            s.transform();
        }
    }
};

void ConvolverNode::set(const AudioSamples* response, bool normalize, double rate)
{
    parts.clear();
    responseChannels = 0;
    if (!response || response->frames() == 0)
        return;
    float scale = 1;
    if (normalize) {
        double power = 0;
        for (const auto& c : response->channels)
            for (float v : c)
                power += double(v) * v;
        power = std::max(std::sqrt(power / double(response->channels.size() * response->frames())), 0.000125);
        scale = float(0.00125 / power * 44100 / response->rate * (response->channels.size() == 4 ? 0.5 : 1));
    }
    responseChannels = int(response->channels.size());
    // (Two inputs with one response, or one with two, use the parts of both sides.)
    if (responseChannels == 1)
        for (int i = 0; i < 2; ++i)
            parts.push_back(std::make_shared<Part>(response->channels[0], scale));
    else
        for (const auto& c : response->channels)
            parts.push_back(std::make_shared<Part>(c, scale));
    tail = int(response->frames() / kBlock) + 10;
    (void)rate;
}

void ConvolverNode::run(Graph&)
{
    Bus& in = mix(0);
    Bus& out = outputs[0];
    const bool mono = responseChannels == 1 && in.channels == 1;
    out.clear(mono || parts.empty() ? 1 : 2);
    if (parts.empty() || (in.silent && quiet > tail))
        return;
    const float *left = in.at(0), *right = in.at(in.channels > 1 ? 1 : 0);
    parts[0]->run(left, out.at(0));
    if (responseChannels == 4) {
        parts[1]->run(left, out.at(1));
        parts[2]->run(right, out.at(0));
        parts[3]->run(right, out.at(1));
    } else if (!mono) {
        parts[1]->run(right, out.at(1));
    }
    float most = 0;
    for (float v : out.samples)
        most = std::max(most, std::abs(v));
    out.silent = in.silent && most < 1e-8f;
}

void ScriptNode::run(Graph& graph)
{
    Bus& in = mix(0);
    in.silent = false;
    if (this->in.empty()) {
        this->in.resize(std::size_t(size * inChannels));
        out.resize(std::size_t(size * outChannels));
    }
    for (int c = 0; c < inChannels && c < in.channels; ++c)
        std::copy(in.at(c), in.at(c) + kBlock, this->in.begin() + c * size + at);
    outputs[0].clear(std::max(outChannels, 1));
    for (int c = 0; c < outChannels; ++c)
        std::copy(out.begin() + c * size + at, out.begin() + c * size + at + kBlock, outputs[0].at(c));
    outputs[0].silent = false;
    at += kBlock;
    if (at < size)
        return;
    at = 0;
    const double time = graph.time() + double(kBlock + size) / graph.rate;
    if (graph.runScript) {
        out = graph.runScript(id, graph.time() + kBlock / graph.rate, std::vector<float>(this->in));
        out.resize(std::size_t(size * outChannels));
        return;
    }
    if (ready.empty()) {
        std::fill(out.begin(), out.end(), 0.0f);
    } else {
        out = std::move(ready.front());
        out.resize(std::size_t(size * outChannels));
        ready.erase(ready.begin());
    }
    if (graph.notify)
        graph.notify({GraphEvent::Script, id, time, false, this->in});
}

void StreamNode::run(Graph& graph)
{
    Bus& out = outputs[0];
    out.clear(2);
    if (!queue)
        return;
    const double step = 48000 / graph.rate;
    std::vector<float> stereo(2 * std::size_t(kBlock * step + 2));
    const int count = queue->pull(stereo.data(), int(step == 1 ? kBlock : kBlock * step + at));
    if (step == 1) {
        for (int i = 0; i < count; ++i)
            out.at(0)[i] = stereo[2 * i], out.at(1)[i] = stereo[2 * i + 1];
    } else {
        int used = 0;
        for (int i = 0; i < kBlock; ++i) {
            for (; at >= 1; at -= 1) {
                for (int side = 0; side < 2; ++side)
                    last[side] = next[side], next[side] = used < count ? stereo[2 * used + side] : 0;
                ++used;
            }
            for (int side = 0; side < 2; ++side)
                out.at(side)[i] = last[side] + float(at) * (next[side] - last[side]);
            at += step;
        }
    }
    out.silent = count == 0;
}

void TapNode::run(Graph&)
{
    if (!sink)
        return;
    const Bus& in = mix(0);
    float stereo[2 * kBlock];
    for (int i = 0; i < kBlock; ++i)
        stereo[2 * i] = in.at(0)[i], stereo[2 * i + 1] = in.at(in.channels > 1 ? 1 : 0)[i];
    sink(stereo, kBlock);
}

void SoundQueue::push(const float* stereo, int frames)
{
    std::lock_guard<std::mutex> lock(mutex_);
    data_.insert(data_.end(), stereo, stereo + 2 * frames);
    constexpr std::size_t kMost = 2 * 9600;  // (0.2 s)
    if (data_.size() > kMost)
        data_.erase(data_.begin(), data_.end() - std::ptrdiff_t(kMost / 2));
}

int SoundQueue::pull(float* stereo, int frames)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const int count = std::min(frames, int(data_.size() / 2));
    std::copy(data_.begin(), data_.begin() + 2 * count, stereo);
    data_.erase(data_.begin(), data_.begin() + 2 * count);
    return count;
}

// ------------------------------------------------------------------------------------------------- graph ---

Graph::Graph(double r, int channels) : rate(r)
{
    destination = add(NodeKind::Destination, 1, 1);
    destination->channelCount = channels;
    destination->channelMode = 2;
    listener = add(NodeKind::Listener, 0, 1);
}

Graph::~Graph() = default;

SoundNode* Graph::add(NodeKind kind, int inputs, int outputs)
{
    std::unique_ptr<SoundNode> node;
    std::vector<Param> params;
    const float nyquist = float(rate / 2), bends = 153600;
    const auto param = [&](float value, float low = -3.4028235e38f, float high = 3.4028235e38f, bool audioRate = true) {
        Param p;
        p.value = value, p.low = low, p.high = high, p.audioRate = audioRate;
        params.push_back(std::move(p));
    };
    switch (kind) {
    case NodeKind::Destination: node = std::make_unique<SumNode>(); break;
    case NodeKind::Listener:
        node = std::make_unique<SumNode>();
        for (float v : {0, 0, 0, 0, 0, -1, 0, 1, 0})
            param(v);
        inputs = 1;
        break;
    case NodeKind::Gain: node = std::make_unique<GainNode>(), param(1); break;
    case NodeKind::Delay: node = std::make_unique<DelayNode>(), param(0, 0, 1); break;
    case NodeKind::Buffer: node = std::make_unique<BufferNode>(), param(1), param(0), params[0].audioRate = params[1].audioRate = false; break;
    case NodeKind::Oscillator: node = std::make_unique<OscillatorNode>(), param(440, -nyquist, nyquist), param(0, -bends, bends); break;
    case NodeKind::Constant: node = std::make_unique<ConstantNode>(), param(1); break;
    case NodeKind::Biquad: node = std::make_unique<BiquadNode>(), param(350, 0, nyquist), param(0, -bends, bends), param(1), param(0, -3.4028235e38f, 1541); break;
    case NodeKind::Iir: node = std::make_unique<IirNode>(); break;
    case NodeKind::StereoPanner: node = std::make_unique<StereoPannerNode>(), param(0, -1, 1); break;
    case NodeKind::Panner:
        node = std::make_unique<PannerNode>();
        for (float v : {0, 0, 0, 1, 0, 0})
            param(v);
        break;
    case NodeKind::Compressor:
        node = std::make_unique<CompressorNode>();
        param(-24, -100, 0, false), param(30, 0, 40, false), param(12, 1, 20, false), param(0.003f, 0, 1, false), param(0.25f, 0, 1, false);
        break;
    case NodeKind::Analyser: node = std::make_unique<AnalyserNode>(); break;
    case NodeKind::Shaper: node = std::make_unique<ShaperNode>(); break;
    case NodeKind::Convolver: node = std::make_unique<ConvolverNode>(); break;
    case NodeKind::Splitter: node = std::make_unique<SplitterNode>(); break;
    case NodeKind::Merger: node = std::make_unique<MergerNode>(); break;
    case NodeKind::Script: node = std::make_unique<ScriptNode>(); break;
    case NodeKind::Stream: node = std::make_unique<StreamNode>(); break;
    case NodeKind::Tap: node = std::make_unique<TapNode>(); break;
    }
    node->kind = kind;
    node->id = ++nextId_;
    node->params = std::move(params);
    node->inputs.resize(std::size_t(inputs));
    node->outputs.resize(std::size_t(outputs));
    SoundNode* out = node.get();
    nodes.emplace(out->id, std::move(node));
    dirty_ = true;
    return out;
}

void Graph::connect(SoundNode* from, int output, SoundNode* to, int input)
{
    std::vector<Link>& links = to->inputs[std::size_t(input)];
    if (const Link l{from, output}; std::find(links.begin(), links.end(), l) == links.end())
        links.push_back(l);
    dirty_ = true;
}

void Graph::connect(SoundNode* from, int output, Param& to)
{
    if (const Link l{from, output}; std::find(to.inputs.begin(), to.inputs.end(), l) == to.inputs.end())
        to.inputs.push_back(l);
    dirty_ = true;
}

bool Graph::disconnect(SoundNode* from, int output, SoundNode* to, int input, int param)
{
    bool found = false;
    const auto drop = [&](std::vector<Link>& links) {
        found = std::erase_if(links, [&](const Link& l) { return l.from == from && (output < 0 || l.output == output); }) > 0 || found;
    };
    for (auto& [id, node] : nodes) {
        if (to && node.get() != to)
            continue;
        if (param < 0)
            for (std::size_t i = 0; i < node->inputs.size(); ++i)
                if (input < 0 || int(i) == input)
                    drop(node->inputs[i]);
        if (param >= 0 || !to)
            for (std::size_t i = 0; i < node->params.size(); ++i)
                if (param < 0 || int(i) == param)
                    drop(node->params[i].inputs);
    }
    dirty_ = true;
    return found;
}

/// Each node after the nodes that it gets sound from. A cycle needs a delay, which then gives the sound of the blocks
/// before; the nodes of a cycle without one are silent.
void Graph::order()
{
    dirty_ = false;
    for (auto& [id, node] : nodes)
        node->looped = false;
    const auto sources = [](SoundNode& n) {
        std::vector<SoundNode*> out;
        if (n.looped)
            return out;
        for (const auto& links : n.inputs)
            for (const Link& l : links)
                out.push_back(l.from);
        for (const Param& p : n.params)
            for (const Link& l : p.inputs)
                out.push_back(l.from);
        return out;
    };
    struct Step
    {
        SoundNode* node;
        std::vector<SoundNode*> sources;
        std::size_t next = 0;
    };
    for (bool again = true; again;) {
        again = false;
        order_.clear();
        for (auto& [id, node] : nodes)
            node->state = 0;
        for (auto& [id, first] : nodes) {
            if (first->state != 0)
                continue;
            std::vector<Step> path;
            first->state = 1;
            path.push_back({first.get(), sources(*first)});
            while (!path.empty() && !again) {
                Step& s = path.back();
                if (s.next == s.sources.size()) {
                    s.node->state = 2;
                    order_.push_back(s.node);
                    path.pop_back();
                    continue;
                }
                SoundNode* n = s.sources[s.next++];
                if (n->state == 2)
                    continue;
                if (n->state == 0) {
                    n->state = 1;
                    path.push_back({n, sources(*n)});
                    continue;
                }
                // A cycle: from `n` to the end of the path.
                std::size_t from = path.size() - 1;
                while (path[from].node != n)
                    --from;
                bool delayed = false;
                for (std::size_t i = from; i < path.size() && !delayed; ++i)
                    delayed = path[i].node->kind == NodeKind::Delay && (path[i].node->looped = true);
                for (std::size_t i = from; i < path.size() && !delayed; ++i)
                    path[i].node->looped = true;
                again = true;
            }
            if (again)
                break;
        }
    }
}

/// Lets go of the nodes that the script does not have and that will make no sound.
void Graph::clean()
{
    for (auto& [id, node] : nodes)
        node->state = node->held || node->active() || node->quiet <= node->tail && node->tail > 0 || node->kind == NodeKind::Destination || node->kind == NodeKind::Listener;
    for (bool again = true; again;) {
        again = false;
        for (SoundNode* n : order_) {
            if (n->state)
                continue;
            for (const auto& links : n->inputs)
                for (const Link& l : links)
                    n->state = n->state || l.from->state;
            again = again || n->state;
        }
    }
    const auto dead = [](const Link& l) { return !l.from->state; };
    for (auto& [id, node] : nodes) {
        for (auto& links : node->inputs)
            std::erase_if(links, dead);
        for (Param& p : node->params)
            std::erase_if(p.inputs, dead);
    }
    if (std::erase_if(nodes, [](const auto& n) { return !n.second->state; }) > 0)
        order();
}

const Bus& Graph::renderBlock()
{
    std::lock_guard<std::recursive_mutex> lock(mutex);
    if (dirty_)
        order();
    if (++sinceClean_ >= 200) {
        sinceClean_ = 0;
        clean();
    }
    const double now = time();
    for (Param& p : listener->params)
        p.compute(now, rate);
    for (std::size_t i = 0; i < order_.size(); ++i) {
        SoundNode& n = *order_[i];
        if (&n == listener)
            continue;
        for (Param& p : n.params)
            p.compute(now, rate);
        if (n.looped && n.kind != NodeKind::Delay) {
            for (Bus& b : n.outputs)
                b.clear(1);
        } else {
            n.run(*this);
        }
        const bool silent = std::all_of(n.outputs.begin(), n.outputs.end(), [](const Bus& b) { return b.silent; });
        n.quiet = silent ? n.quiet + 1 : 0;
    }
    for (SoundNode* n : order_)
        if (n->looped && n->kind == NodeKind::Delay)
            static_cast<DelayNode*>(n)->write();
    frame_ += kBlock;
    return destination->outputs[0];
}

void Graph::render(float* stereo, int frames)
{
    while (int(rest_.size()) < 2 * frames) {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        const Bus& all = renderBlock();
        Bus two;
        two.clear(2);
        two.add(all, true);
        const std::size_t from = rest_.size();
        rest_.resize(from + 2 * kBlock);
        float most = 0;
        for (int i = 0; i < kBlock; ++i)
            for (int c = 0; c < 2; ++c) {
                const float v = two.at(c)[i], limited = v == v ? std::clamp(v, -1.0f, 1.0f) : 0;
                rest_[from + std::size_t(2 * i + c)] = limited;
                most = std::max(most, std::abs(limited));
            }
        // (A second without sound is the end of it.)
        quietBlocks_ = most > 1e-4f ? 0 : quietBlocks_ + 1;
        const bool loud = quietBlocks_ < int(rate / kBlock);
        if (loud != loud_ && (loud_ || quietBlocks_ == 0)) {
            loud_ = loud;
            if (notify)
                notify({GraphEvent::Sound, 0, 0, loud});
        }
    }
    std::copy(rest_.begin(), rest_.begin() + 2 * frames, stereo);
    rest_.erase(rest_.begin(), rest_.begin() + 2 * frames);
}

Player::Player(platform::Platform& platform, std::shared_ptr<Graph> graph)
{
    thread_ = std::thread([this, &platform, graph = std::move(graph)] {
        using Clock = std::chrono::steady_clock;
        std::unique_ptr<platform::AudioDevice> device = platform.openAudio(graph->rate);
        std::vector<float> data;
        Clock::time_point clock = Clock::now(), retry = clock + std::chrono::seconds(2);
        while (!stop_) {
            int frames = 0;
            device_ = device != nullptr;
            if (device) {
                frames = device->wait();
                if (frames < 0) {
                    device.reset();
                    clock = Clock::now();
                    retry = clock;
                    continue;
                }
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                const auto now = Clock::now();
                frames = std::min(int(std::chrono::duration<double>(now - clock).count() * graph->rate), 4096);
                clock = now;
                if (now >= retry) {
                    retry = now + std::chrono::seconds(2);
                    device = platform.openAudio(graph->rate);
                }
            }
            if (frames <= 0)
                continue;
            data.resize(std::size_t(frames) * 2);
            graph->render(data.data(), frames);
            if (device)
                device->write(data.data(), frames);
        }
    });
}

Player::~Player()
{
    stop_ = true;
    thread_.join();
}

// ------------------------------------------------------------------------------------------------- tools ---

Fft::Fft(int size) : size_(size), turns_(std::size_t(size / 2)), order_(std::size_t(size))
{
    for (int i = 0; i < size / 2; ++i)
        turns_[std::size_t(i)] = std::complex<float>(std::polar(1.0, -2 * 3.14159265358979323846 * i / size));
    for (int i = 1, j = 0; i < size; ++i) {
        int bit = size >> 1;
        for (; j & bit; bit >>= 1)
            j ^= bit;
        j ^= bit;
        order_[std::size_t(i)] = j;
    }
}

void Fft::run(std::complex<float>* data, bool inverse) const
{
    for (int i = 0; i < size_; ++i)
        if (const int j = order_[std::size_t(i)]; i < j)
            std::swap(data[i], data[j]);
    float* d = reinterpret_cast<float*>(data);
    const float sign = inverse ? -1.0f : 1.0f;
    for (int half = 1; half < size_; half *= 2) {
        const int step = size_ / (2 * half);
        for (int from = 0; from < size_; from += 2 * half)
            for (int k = 0; k < half; ++k) {
                const std::complex<float> t = turns_[std::size_t(k * step)];
                const float re = t.real(), im = t.imag() * sign;
                float *a = d + 2 * (from + k), *b = a + 2 * half;
                const float x = b[0] * re - b[1] * im, y = b[0] * im + b[1] * re;
                b[0] = a[0] - x, b[1] = a[1] - y;
                a[0] += x, a[1] += y;
            }
    }
}

std::shared_ptr<AudioSamples> readWav(const std::string& bytes)
{
    const auto number = [&](std::size_t at, int size) {
        std::uint32_t v = 0;
        for (int i = 0; i < size; ++i)
            v |= std::uint32_t(std::uint8_t(bytes[at + std::size_t(i)])) << (8 * i);
        return v;
    };
    if (bytes.size() < 44 || bytes.compare(0, 4, "RIFF") != 0 || bytes.compare(8, 4, "WAVE") != 0)
        return nullptr;
    std::uint32_t format = 0, channels = 0, rate = 0, bits = 0;
    for (std::size_t at = 12; at + 8 <= bytes.size();) {
        const std::size_t size = number(at + 4, 4), from = at + 8, have = std::min(size, bytes.size() - from);
        if (bytes.compare(at, 4, "fmt ") == 0 && have >= 16) {
            format = number(from, 2), channels = number(from + 2, 2), rate = number(from + 4, 4), bits = number(from + 14, 2);
            if (format == 0xFFFE && have >= 26)
                format = number(from + 24, 2);
        } else if (bytes.compare(at, 4, "data") == 0) {
            const std::size_t one = bits / 8;
            if (channels == 0 || channels > kMaxChannels || rate < 3000 || rate > 768000 || !(format == 1 ? one >= 1 && one <= 4 : format == 3 && one == 4))
                return nullptr;
            auto out = std::make_shared<AudioSamples>();
            out->rate = rate;
            const std::size_t frames = have / (one * channels);
            out->channels.assign(channels, std::vector<float>(frames));
            for (std::size_t i = 0; i < frames; ++i)
                for (std::size_t c = 0; c < channels; ++c) {
                    const std::uint32_t v = number(from + (i * channels + c) * one, int(one));
                    float& to = out->channels[c][i];
                    if (format == 3)
                        std::memcpy(&to, &v, 4);
                    else
                        to = one == 1 ? (float(v) - 128) / 128 : float(double(std::int32_t(v << (32 - 8 * one))) / 2147483648.0);
                }
            return out;
        }
        at = from + have + (size & 1);
    }
    return nullptr;
}

std::shared_ptr<AudioSamples> resample(std::shared_ptr<AudioSamples> samples, double rate)
{
    if (!samples || samples->rate == rate)
        return samples;
    // (A sinc with a window, 32 samples wide; wider when the rate goes down. 256 places between two samples.)
    const double ratio = samples->rate / rate, cut = std::min(1.0, 1 / ratio) * 0.95;
    const int half = int(std::ceil(16 / cut)), places = 256;
    std::vector<float> table(std::size_t((places + 1) * 2 * half));
    for (int p = 0; p <= places; ++p) {
        double sum = 0;
        float* row = &table[std::size_t(p * 2 * half)];
        for (int k = 0; k < 2 * half; ++k) {
            const double x = k - half + 1 - double(p) / places, w = 3.14159265358979323846 * x;
            const double window = std::abs(x) < half ? 0.42 + 0.5 * std::cos(w / half) + 0.08 * std::cos(2 * w / half) : 0;
            sum += row[k] = float((x == 0 ? cut : std::sin(w * cut) / w) * window);
        }
        for (int k = 0; k < 2 * half; ++k)
            row[k] = float(row[k] / sum);
    }
    auto out = std::make_shared<AudioSamples>();
    out->rate = rate;
    const std::ptrdiff_t have = std::ptrdiff_t(samples->frames()), count = std::ptrdiff_t(std::ceil(double(have) / ratio));
    for (const std::vector<float>& in : samples->channels) {
        std::vector<float>& to = out->channels.emplace_back(std::size_t(count));
        for (std::ptrdiff_t i = 0; i < count; ++i) {
            const double place = double(i) * ratio;
            const std::ptrdiff_t k = std::ptrdiff_t(place), first = k - half + 1;
            const float* row = &table[std::size_t(int((place - double(k)) * places + 0.5) * 2 * half)];
            float sum = 0;
            for (std::ptrdiff_t j = std::max<std::ptrdiff_t>(0, -first); j < 2 * half && first + j < have; ++j)
                sum += in[std::size_t(first + j)] * row[j];
            to[std::size_t(i)] = sum;
        }
    }
    return out;
}

}  // namespace webkit::audio
