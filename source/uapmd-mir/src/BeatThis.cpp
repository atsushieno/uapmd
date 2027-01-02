#include "BeatThis.hpp"
#include "ClipTranscription.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <format>
#include <optional>
#include <random>
#include <stdexcept>
#include <thread>
#include <choc/audio/choc_AudioFileFormat_WAV.h>
#include <choc/text/choc_JSON.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <crt_externs.h>
#else
extern char** environ;
#endif
#endif

namespace uapmd_mir {
namespace {

namespace fs = std::filesystem;
constexpr uint32_t kModelRate = 22050;

struct WorkingDirectory {
    fs::path path;

    WorkingDirectory() {
#ifdef _WIN32
        std::random_device random;
        path = fs::temp_directory_path() / std::format("uapmd-beats-{:08x}{:08x}", random(), random());
        if (!fs::create_directory(path))
            throw std::runtime_error("Cannot create Beat This! working directory");
#else
        auto pattern = (fs::temp_directory_path() / "uapmd-beats-XXXXXX").string();
        if (!mkdtemp(pattern.data()))
            throw std::system_error(errno, std::generic_category(), "mkdtemp");
        path = pattern;
#endif
    }

    ~WorkingDirectory() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

// Open a private reader so the worker never walks the live timeline. Both the
// trim and the clip length are in project frames, not native file frames.
void prepareInput(const uapmd::ProjectClipSnapshot& clip, const fs::path& path,
                  const std::atomic<bool>& cancel) {
    auto reader = uapmd::createAudioFileReaderFromPath(clip.filepath);
    if (!reader)
        throw std::runtime_error("Cannot open the audio clip");
    const auto props = reader->getProperties();
    const auto ratio = props.sampleRate / clip.sampleRate;
    const auto start = std::llround(clip.sourceOffsetSamples * ratio);
    const auto end = std::min<int64_t>(props.numFrames,
        std::llround((clip.sourceOffsetSamples + clip.durationSamples) * ratio));
    if (start < 0 || start >= end || !props.numChannels || !props.sampleRate)
        throw std::runtime_error("Invalid audio clip range");

    constexpr size_t blockSize = 8192;
    std::vector<std::vector<float>> channels(props.numChannels, std::vector<float>(blockSize));
    std::vector<float*> pointers;
    for (auto& channel : channels)
        pointers.push_back(channel.data());
    std::vector<float> mono(end - start);
    for (size_t offset = 0; offset < mono.size(); offset += blockSize) {
        if (cancel.load())
            return;
        const auto count = std::min(blockSize, mono.size() - offset);
        reader->readFrames(start + offset, count, pointers.data(), props.numChannels);
        for (size_t i = 0; i < count; ++i) {
            for (const auto& channel : channels)
                mono[offset + i] += channel[i];
            mono[offset + i] /= static_cast<float>(props.numChannels);
        }
    }

    // Matching the frontend rate avoids audio.cpp's optional libsoxr path.
    if (props.sampleRate != kModelRate)
        mono = uapmd_pitch::resample(mono, props.sampleRate, kModelRate, &cancel);
    if (cancel.load())
        return;
    if (mono.size() < 513 || mono.size() > (UINT32_MAX - 4096) / sizeof(float))
        throw std::runtime_error("Audio clip is too short or too large for Beat This!");

    choc::audio::AudioFileProperties wav;
    wav.sampleRate = kModelRate;
    wav.numChannels = 1;
    // CHOC increments numFrames as samples are appended.
    wav.bitDepth = choc::audio::BitDepth::float32;
    auto writer = choc::audio::WAVAudioFileFormat<true>().createWriter(path, wav);
    const float* samples = mono.data();
    if (!writer || !writer->appendFrames(choc::buffer::createChannelArrayView(
            &samples, 1, static_cast<uint32_t>(mono.size()))) || !writer->flush())
        throw std::runtime_error("Cannot write temporary audio for Beat This!");
}

fs::path setting(const char* name, const char* fallback) {
    const auto* value = std::getenv(name);
    return value && *value ? value : fallback;
}

// No shell. Keep the child handle until it exits, including on cancellation
// or addin withdrawal. The CLI and its ggml never enter the host process.
void runAudioCpp(const fs::path& input, const fs::path& output, const std::atomic<bool>& cancel) {
    const auto model = setting("UAPMD_BEAT_THIS_MODEL", UAPMD_BEAT_THIS_MODEL);
    if (!fs::is_regular_file(model))
        throw std::runtime_error("Set UAPMD_BEAT_THIS_MODEL to a Beat This! GGUF file");
    std::vector<fs::path> args{
        setting("UAPMD_AUDIOCPP_CLI", UAPMD_AUDIOCPP_CLI),
        "--task", "midi", "--family", "beat_this", "--model", model,
        "--backend", "cpu", "--threads", "4", "--audio", input,
        "--request-option", "output_format=json", "--out", output
    };
#ifdef _WIN32
    std::wstring command;
    for (const auto& arg : args) {
        if (arg.native().find(L'"') != std::wstring::npos)
            throw std::runtime_error("Invalid audio.cpp path");
        command += L"\"" + arg.native() + L"\" ";
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &startup, &child))
        throw std::system_error(GetLastError(), std::system_category(), "Cannot start audiocpp_cli");
    CloseHandle(child.hThread);
    while (WaitForSingleObject(child.hProcess, 40) == WAIT_TIMEOUT)
        if (cancel.load()) {
            TerminateProcess(child.hProcess, 1);
            WaitForSingleObject(child.hProcess, INFINITE);
            break;
        }
    DWORD code{};
    const bool success = GetExitCodeProcess(child.hProcess, &code) && code == 0;
    CloseHandle(child.hProcess);
#else
    std::vector<char*> argv;
    for (const auto& arg : args)
        argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);
#ifdef __APPLE__
    auto env = *_NSGetEnviron();
#else
    auto env = environ;
#endif
    pid_t pid{};
    if (int error = posix_spawnp(&pid, argv[0], nullptr, nullptr, argv.data(), env))
        throw std::system_error(error, std::generic_category(), "Cannot start audiocpp_cli");
    int status{};
    while (true) {
        auto result = waitpid(pid, &status, WNOHANG);
        if (result == pid)
            break;
        if (result < 0 && errno != EINTR)
            throw std::system_error(errno, std::generic_category(), "waitpid");
        if (cancel.load()) {
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
                continue;
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }
    const bool success = WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
    if (!success && !cancel.load())
        throw std::runtime_error("audiocpp_cli failed. Check Beat This! support and the GGUF model");
}

std::vector<double> readTimes(const choc::value::ValueView& values, double duration) {
    if (!values.isArray())
        throw std::runtime_error("Missing Beat This! timestamp array");
    std::vector<double> times;
    for (const auto& value : values) {
        if (!value.isFloat() && !value.isInt())
            throw std::runtime_error("Non-numeric Beat This! timestamp");
        const auto time = value.get<double>();
        if (!std::isfinite(time) || time < 0 || time > duration ||
            (!times.empty() && time <= times.back()))
            throw std::runtime_error("Invalid Beat This! timestamp");
        times.push_back(time);
    }
    return times;
}

MasterClip makeBeatMap(const uapmd::ProjectClipSnapshot& clip, uint32_t resolution,
                       const std::string& json, BeatGridMode mode) {
    const auto data = choc::json::parse(json);
    const auto duration = clip.durationSamples / clip.sampleRate;
    const auto beats = readTimes(data["beats"], duration);
    const auto downbeats = readTimes(data["downbeats"], duration);
    const auto grid = fitBeatGrid(beats, mode);

    // Keep quarter-note indices exact even when the fitted beat times move.
    MasterClip result;
    result.tick_resolution = resolution;
    const auto tick = [resolution](size_t index) { return uint64_t(index) * resolution; };
    for (size_t i = 0; i + 1 < grid.size(); ++i) {
        const auto& from = grid[i];
        const auto& to = grid[i + 1];
        const double bpm = 60.0 * (to.beat - from.beat) / (to.seconds - from.seconds);
        if (!std::isfinite(bpm) || bpm < 6000000000.0 / UINT32_MAX || bpm > 960.0)
            throw std::runtime_error("Beat interval outside the supported tempo range");
        if (result.tempos.empty() || std::abs(result.tempos.back().bpm - bpm) > 1e-6)
            result.tempos.push_back({tick(from.beat), bpm});
    }
    result.bpm = result.tempos.front().bpm;
    result.position = uapmd::TimelinePosition::fromSamples(
        clip.position.samples + std::llround(grid.front().seconds * clip.sampleRate),
        static_cast<int32_t>(clip.sampleRate), result.bpm);
    const auto& last = grid[grid.size() - 2];
    result.end_tick = tick(last.beat) + std::llround(
        std::max(0.0, duration - last.seconds) * result.tempos.back().bpm * resolution / 60.0);

    // Count quarter-note pulses between downbeats. Represent a short
    // pickup explicitly: otherwise MidiClipSourceNode extends the first
    // full meter back to tick zero and the ruler loses the bar boundary.
    std::optional<size_t> previous;
    for (double downbeat : downbeats) {
        auto it = std::lower_bound(beats.begin(), beats.end(), downbeat);
        if (it == beats.end() || *it != downbeat)
            throw std::runtime_error("Downbeat missing from Beat This! beat array");
        const auto index = static_cast<size_t>(it - beats.begin());
        if (previous) {
            const auto count = index - *previous;
            if (count >= 2 && count <= 16) {
                if (tick(*previous) >= result.end_tick)
                    break;
                if (result.signatures.empty() && *previous > 0 && *previous < count)
                    result.signatures.push_back({0, static_cast<uint8_t>(*previous), 4});
                if (result.signatures.empty() || result.signatures.back().numerator != count)
                    result.signatures.push_back({tick(*previous), static_cast<uint8_t>(count), 4});
            }
        }
        previous = index;
    }
    return result;
}

} // namespace

MasterClip analyzeBeats(const uapmd::ProjectClipSnapshot& clip, uint32_t resolution,
                        const std::atomic<bool>& cancel, BeatGridMode mode) {
    WorkingDirectory work;
    const auto input = work.path / "clip.wav";
    const auto output = work.path / "beats.json";
    prepareInput(clip, input, cancel);
    if (cancel.load())
        return {};
    runAudioCpp(input, output, cancel);
    if (cancel.load())
        return {};
    std::ifstream file(output);
    if (!file)
        throw std::runtime_error("Missing Beat This! output");
    return makeBeatMap(clip, resolution, std::string(std::istreambuf_iterator<char>(file), {}), mode);
}

} // namespace uapmd_mir
