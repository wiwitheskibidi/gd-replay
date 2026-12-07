// Writing .mp4 videos, two ways:
//
// Replay videos (the Video button in the Replay menu)
// - CCScheduler::update always gets exactly one video frame of time, so the game moves in
//   even steps however fast or slow it really runs. The video is perfectly smooth.
// - The level's song is decoded from its file with GD's FMOD, since the game isn't running
//   at real speed.
//
// Screen recordings (the floating record button)
// - Whatever is on screen, in real time: menus, levels, the editor.
// - Frames are placed by the clock; if the game draws slower than the video's FPS, the
//   last picture is repeated so the video keeps time.
// - Sound is taken from the end of FMOD's master channel group, so it's exactly what you
//   hear: music, sound effects, menus.
//
// Both: right before each frame is shown (CCEGLView::swapBuffers) the picture is copied out
// of the back buffer, then the record button is drawn on top, so it's on screen but never
// in the video. A worker thread converts the picture to NV12 and feeds Windows' own H.264
// and AAC encoders (Media Foundation), so nothing has to be installed.

#include "render.hpp"
#include "replay.hpp"

#include <Geode/modify/CCEGLView.hpp>
#include <Geode/modify/CCScheduler.hpp>

#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

using namespace geode::prelude;
using Microsoft::WRL::ComPtr;

namespace replay::render {
    namespace {
        std::string hresultText(HRESULT hr) {
            return fmt::format("error 0x{:08X}", static_cast<uint32_t>(hr));
        }

        std::wstring widen(std::string const& text) {
            if (text.empty()) return {};
            int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
            std::wstring out(static_cast<size_t>(size), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
            return out;
        }

        std::string narrow(std::wstring const& text) {
            if (text.empty()) return {};
            int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
            std::string out(static_cast<size_t>(size), '\0');
            WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
            return out;
        }

        uint8_t clampByte(int value) {
            return static_cast<uint8_t>(value < 0 ? 0 : (value > 255 ? 255 : value));
        }

        // glReadPixels gives BGRA rows from the bottom up; the encoder takes NV12 from the
        // top down (BT.709, TV range).
        void bgraToNV12(uint8_t const* bgra, uint8_t* out, int width, int height) {
            uint8_t* yPlane = out;
            uint8_t* uvPlane = out + size_t(width) * size_t(height);
            size_t const rowBytes = size_t(width) * 4;
            for (int y = 0; y < height; y += 2) {
                uint8_t const* rowTop = bgra + size_t(height - 1 - y) * rowBytes;
                uint8_t const* rowBottom = bgra + size_t(height - 2 - y) * rowBytes;
                uint8_t* yTop = yPlane + size_t(y) * size_t(width);
                uint8_t* yBottom = yTop + width;
                uint8_t* uv = uvPlane + size_t(y / 2) * size_t(width);
                for (int x = 0; x < width; x += 2) {
                    uint8_t const* px[4] = {
                        rowTop + x * 4, rowTop + x * 4 + 4, rowBottom + x * 4, rowBottom + x * 4 + 4
                    };
                    uint8_t* luma[4] = { yTop + x, yTop + x + 1, yBottom + x, yBottom + x + 1 };
                    int rSum = 0, gSum = 0, bSum = 0;
                    for (int i = 0; i < 4; i++) {
                        int b = px[i][0], g = px[i][1], r = px[i][2];
                        *luma[i] = static_cast<uint8_t>(((47 * r + 157 * g + 16 * b + 128) >> 8) + 16);
                        rSum += r;
                        gSum += g;
                        bSum += b;
                    }
                    int r = (rSum + 2) >> 2, g = (gSum + 2) >> 2, b = (bSum + 2) >> 2;
                    uv[x] = clampByte(((-26 * r - 86 * g + 112 * b + 128) >> 8) + 128);
                    uv[x + 1] = clampByte(((112 * r - 102 * g - 10 * b + 128) >> 8) + 128);
                }
            }
        }

        // ---------------------------------------------------------------- music

        // Streams a song file through GD's FMOD and gives back 16-bit stereo at 44.1 or
        // 48 kHz (the rates the AAC encoder takes), resampling if the file has another rate.
        class Music {
        public:
            static std::unique_ptr<Music> open(std::string const& path, double startSeconds) {
                if (path.empty()) return nullptr;
                auto engine = FMODAudioEngine::sharedEngine();
                if (!engine || !engine->m_system) return nullptr;

                FMOD::Sound* sound = nullptr;
                auto mode = static_cast<FMOD_MODE>(FMOD_OPENONLY | FMOD_ACCURATETIME);
                if (engine->m_system->createSound(path.c_str(), mode, nullptr, &sound) != FMOD_OK || !sound) {
                    return nullptr;
                }

                auto music = std::unique_ptr<Music>(new Music());
                music->m_sound = sound;
                int bits = 0;
                float frequency = 0.f;
                if (sound->getFormat(nullptr, &music->m_format, &music->m_channels, &bits) != FMOD_OK ||
                    sound->getDefaults(&frequency, nullptr) != FMOD_OK) {
                    return nullptr;
                }
                switch (music->m_format) {
                    case FMOD_SOUND_FORMAT_PCM8: music->m_bytes = 1; break;
                    case FMOD_SOUND_FORMAT_PCM16: music->m_bytes = 2; break;
                    case FMOD_SOUND_FORMAT_PCM24: music->m_bytes = 3; break;
                    case FMOD_SOUND_FORMAT_PCM32: music->m_bytes = 4; break;
                    case FMOD_SOUND_FORMAT_PCMFLOAT: music->m_bytes = 4; break;
                    default: return nullptr;
                }
                if (music->m_channels < 1 || frequency < 1000.f) return nullptr;

                music->m_rate = std::abs(frequency - 44100.f) < 1.f ? 44100 : 48000;
                music->m_step = frequency / music->m_rate;

                double start = std::max(0.0, startSeconds) * frequency;
                auto startFrame = static_cast<uint64_t>(start);
                if (startFrame > 0 && sound->seekData(static_cast<unsigned int>(startFrame)) == FMOD_OK) {
                    music->m_pos = start - double(startFrame);
                }
                else {
                    // can't seek: decode from the top and skip ahead
                    music->m_pos = start;
                }
                return music;
            }

            ~Music() {
                if (m_sound) m_sound->release();
            }

            int rate() const {
                return m_rate;
            }

            // Fills `frames` stereo frames; silence once the song is over.
            void read(int16_t* out, size_t frames) {
                for (size_t i = 0; i < frames; i++) {
                    auto index = static_cast<uint64_t>(m_pos);
                    float frac = static_cast<float>(m_pos - double(index));
                    while (index + 1 >= m_bufStart + bufferedFrames() && !m_ended) {
                        this->decodeMore();
                    }
                    float left = 0.f, right = 0.f;
                    if (index >= m_bufStart && index < m_bufStart + bufferedFrames()) {
                        size_t k = static_cast<size_t>(index - m_bufStart);
                        float l0 = m_buf[k * 2], r0 = m_buf[k * 2 + 1];
                        float l1 = l0, r1 = r0;
                        if (k + 1 < bufferedFrames()) {
                            l1 = m_buf[k * 2 + 2];
                            r1 = m_buf[k * 2 + 3];
                        }
                        left = l0 + (l1 - l0) * frac;
                        right = r0 + (r1 - r0) * frac;
                    }
                    out[i * 2] = toPcm16(left);
                    out[i * 2 + 1] = toPcm16(right);
                    m_pos += m_step;
                }
            }

        private:
            FMOD::Sound* m_sound = nullptr;
            FMOD_SOUND_FORMAT m_format = FMOD_SOUND_FORMAT_NONE;
            int m_channels = 0;
            int m_bytes = 0;
            int m_rate = 48000;
            // source frames per output frame
            double m_step = 1.0;
            // position in source frames, counted from where decoding started
            double m_pos = 0.0;
            // decoded stereo frames, m_buf[0] being source frame m_bufStart
            std::vector<float> m_buf;
            uint64_t m_bufStart = 0;
            std::vector<uint8_t> m_raw;
            bool m_ended = false;

            Music() = default;

            size_t bufferedFrames() const {
                return m_buf.size() / 2;
            }

            static int16_t toPcm16(float value) {
                value = std::clamp(value, -1.f, 1.f);
                return static_cast<int16_t>(value * 32767.f);
            }

            float sampleAt(uint8_t const* p) const {
                switch (m_format) {
                    case FMOD_SOUND_FORMAT_PCM8:
                        return static_cast<int8_t>(p[0]) / 128.f;
                    case FMOD_SOUND_FORMAT_PCM16: {
                        int16_t v;
                        std::memcpy(&v, p, 2);
                        return v / 32768.f;
                    }
                    case FMOD_SOUND_FORMAT_PCM24: {
                        uint32_t u = uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16);
                        if (u & 0x800000u) u |= 0xFF000000u;
                        return static_cast<int32_t>(u) / 8388608.f;
                    }
                    case FMOD_SOUND_FORMAT_PCM32: {
                        int32_t v;
                        std::memcpy(&v, p, 4);
                        return static_cast<float>(v / 2147483648.0);
                    }
                    case FMOD_SOUND_FORMAT_PCMFLOAT: {
                        float v;
                        std::memcpy(&v, p, 4);
                        return v;
                    }
                    default:
                        return 0.f;
                }
            }

            void decodeMore() {
                // forget what's already been played
                auto keepFrom = static_cast<uint64_t>(m_pos);
                if (keepFrom > m_bufStart) {
                    auto drop = static_cast<size_t>(std::min<uint64_t>(keepFrom - m_bufStart, bufferedFrames()));
                    m_buf.erase(m_buf.begin(), m_buf.begin() + drop * 2);
                    m_bufStart += drop;
                }

                size_t const frameBytes = size_t(m_channels) * size_t(m_bytes);
                m_raw.resize(4096 * frameBytes);
                unsigned int got = 0;
                auto result = m_sound->readData(m_raw.data(), static_cast<unsigned int>(m_raw.size()), &got);
                size_t frames = got / frameBytes;
                for (size_t f = 0; f < frames; f++) {
                    uint8_t const* frame = m_raw.data() + f * frameBytes;
                    float left = this->sampleAt(frame);
                    float right = m_channels > 1 ? this->sampleAt(frame + m_bytes) : left;
                    m_buf.push_back(left);
                    m_buf.push_back(right);
                }
                if (result != FMOD_OK || frames == 0) m_ended = true;
            }
        };

        // ---------------------------------------------------------------- game sound

        int16_t floatToPcm16(float value) {
            value = std::clamp(value, -1.f, 1.f);
            return static_cast<int16_t>(value * 32767.f);
        }

        // Stereo float at one rate in, 16-bit stereo at another out, in pieces.
        class Resampler {
        public:
            void setup(double inRate, int outRate) {
                m_step = inRate / outRate;
                m_pos = 0.0;
                m_hasLast = false;
            }

            void process(float const* in, size_t frames, std::vector<int16_t>& out) {
                if (std::abs(m_step - 1.0) < 1e-9) {
                    out.reserve(out.size() + frames * 2);
                    for (size_t i = 0; i < frames * 2; i++) out.push_back(floatToPcm16(in[i]));
                    return;
                }
                m_work.clear();
                if (m_hasLast) m_work.insert(m_work.end(), m_last, m_last + 2);
                m_work.insert(m_work.end(), in, in + frames * 2);
                size_t count = m_work.size() / 2;
                if (count == 0) return;
                while (m_pos + 1.0 < double(count)) {
                    auto i = static_cast<size_t>(m_pos);
                    auto frac = static_cast<float>(m_pos - double(i));
                    for (int c = 0; c < 2; c++) {
                        float a = m_work[i * 2 + c], b = m_work[i * 2 + 2 + c];
                        out.push_back(floatToPcm16(a + (b - a) * frac));
                    }
                    m_pos += m_step;
                }
                // carry the last frame over so the next piece joins up
                m_pos -= double(count - 1);
                m_last[0] = m_work[(count - 1) * 2];
                m_last[1] = m_work[(count - 1) * 2 + 1];
                m_hasLast = true;
            }

        private:
            double m_step = 1.0;
            double m_pos = 0.0;
            float m_last[2] = {0.f, 0.f};
            bool m_hasLast = false;
            std::vector<float> m_work;
        };

        // Filled by FMOD's mixer thread, emptied by the game's thread.
        std::mutex g_soundMutex;
        std::vector<float> g_sound; // stereo float at the mixer's rate
        bool g_soundOn = false;

        FMOD_RESULT F_CALL soundRead(
            FMOD_DSP_STATE*, float* in, float* out, unsigned int length, int inChannels, int* outChannels
        ) {
            // pass the sound through untouched
            int const outCount = outChannels ? *outChannels : inChannels;
            for (unsigned int i = 0; i < length; i++) {
                for (int c = 0; c < outCount; c++) {
                    out[size_t(i) * outCount + c] = c < inChannels ? in[size_t(i) * inChannels + c] : 0.f;
                }
            }

            std::lock_guard lock(g_soundMutex);
            if (!g_soundOn || inChannels < 1) return FMOD_OK;
            // nobody has taken any for a long time (a long load): don't grow forever
            if (g_sound.size() > 48000 * 2 * 30) g_sound.clear();
            size_t base = g_sound.size();
            g_sound.resize(base + size_t(length) * 2);
            for (unsigned int i = 0; i < length; i++) {
                float left = in[size_t(i) * inChannels];
                float right = inChannels > 1 ? in[size_t(i) * inChannels + 1] : left;
                g_sound[base + size_t(i) * 2] = left;
                g_sound[base + size_t(i) * 2 + 1] = right;
            }
            return FMOD_OK;
        }

        // keep running even when everything is quiet, so silence is recorded too
        FMOD_RESULT F_CALL soundShouldProcess(
            FMOD_DSP_STATE*, FMOD_BOOL, unsigned int, FMOD_CHANNELMASK, int, FMOD_SPEAKERMODE
        ) {
            return FMOD_OK;
        }

        // Taps the very end of FMOD's master channel group, after GD's volume settings.
        class GameSound {
        public:
            // FMOD's mixer rate, 0 if there's no sound system
            static int mixRate() {
                auto engine = FMODAudioEngine::sharedEngine();
                if (!engine || !engine->m_system) return 0;
                int rate = 0;
                if (engine->m_system->getSoftwareFormat(&rate, nullptr, nullptr) != FMOD_OK) return 0;
                return rate;
            }

            static std::unique_ptr<GameSound> start(int mixRate, int outRate) {
                auto engine = FMODAudioEngine::sharedEngine();
                if (!engine || !engine->m_system || mixRate <= 0) return nullptr;
                FMOD::ChannelGroup* master = nullptr;
                if (engine->m_system->getMasterChannelGroup(&master) != FMOD_OK || !master) return nullptr;

                FMOD_DSP_DESCRIPTION desc{};
                desc.pluginsdkversion = FMOD_PLUGIN_SDK_VERSION;
                std::strncpy(desc.name, "Replay video sound", sizeof(desc.name) - 1);
                desc.version = 1;
                desc.numinputbuffers = 1;
                desc.numoutputbuffers = 1;
                desc.read = &soundRead;
                desc.shouldiprocess = &soundShouldProcess;
                FMOD::DSP* dsp = nullptr;
                if (engine->m_system->createDSP(&desc, &dsp) != FMOD_OK || !dsp) return nullptr;

                {
                    std::lock_guard lock(g_soundMutex);
                    g_sound.clear();
                    g_soundOn = true;
                }
                if (master->addDSP(FMOD_CHANNELCONTROL_DSP_HEAD, dsp) != FMOD_OK) {
                    std::lock_guard lock(g_soundMutex);
                    g_soundOn = false;
                    dsp->release();
                    return nullptr;
                }

                auto sound = std::unique_ptr<GameSound>(new GameSound());
                sound->m_dsp = dsp;
                sound->m_master = master;
                sound->m_resampler.setup(mixRate, outRate);
                return sound;
            }

            ~GameSound() {
                {
                    std::lock_guard lock(g_soundMutex);
                    g_soundOn = false;
                    g_sound.clear();
                }
                if (m_master && m_dsp) m_master->removeDSP(m_dsp);
                if (m_dsp) m_dsp->release();
            }

            // Adds everything mixed since the last call, as 16-bit stereo at the video's rate.
            void take(std::vector<int16_t>& out) {
                {
                    std::lock_guard lock(g_soundMutex);
                    m_taken.swap(g_sound);
                    g_sound.clear();
                }
                m_resampler.process(m_taken.data(), m_taken.size() / 2, out);
                m_taken.clear();
            }

        private:
            FMOD::DSP* m_dsp = nullptr;
            FMOD::ChannelGroup* m_master = nullptr;
            Resampler m_resampler;
            std::vector<float> m_taken;

            GameSound() = default;
        };

        // ---------------------------------------------------------------- encoder

        struct Frame {
            // BGRA, bottom row first
            std::vector<uint8_t> pixels;
            // how many video frames show this picture
            uint32_t copies = 1;
            // video frames, before this one, that keep showing the previous picture
            // (the game drew slower than the video's FPS)
            uint32_t repeatPrevious = 0;
            // 16-bit stereo to add to the sound track
            std::vector<int16_t> audio;
        };

        struct EncoderOptions {
            std::filesystem::path file;
            int width = 0;
            int height = 0;
            int fps = 60;
            uint32_t bitrate = 20'000'000;
            // 0 = no sound track
            int audioRate = 0;
            bool gpu = false;
        };

        #define REPLAY_TRY_HR(expr, what)                                       \
            do {                                                                \
                HRESULT hr_ = (expr);                                           \
                if (FAILED(hr_)) return fmt::format("{} ({})", what, hresultText(hr_)); \
            } while (0)

        class Encoder {
        public:
            static Result<std::unique_ptr<Encoder>> start(EncoderOptions options) {
                auto encoder = std::unique_ptr<Encoder>(new Encoder(std::move(options)));
                std::promise<std::string> ready;
                auto setupResult = ready.get_future();
                encoder->m_thread = std::thread([enc = encoder.get(), ready = std::move(ready)]() mutable {
                    enc->run(ready);
                });
                auto error = setupResult.get();
                if (!error.empty()) {
                    encoder->m_thread.join();
                    return Err(error);
                }
                return Ok(std::move(encoder));
            }

            ~Encoder() {
                this->stopWorker();
            }

            std::vector<uint8_t> takeBuffer() {
                std::lock_guard lock(m_mutex);
                if (m_spare.empty()) return {};
                auto buffer = std::move(m_spare.back());
                m_spare.pop_back();
                return buffer;
            }

            // Waits while a few frames are already queued, so memory stays small.
            void push(Frame frame) {
                std::unique_lock lock(m_mutex);
                m_canPush.wait(lock, [this] { return m_queue.size() < MAX_QUEUED || m_failed; });
                if (m_failed) return;
                m_queue.push_back(std::move(frame));
                m_hasWork.notify_one();
            }

            std::optional<std::string> error() {
                std::lock_guard lock(m_mutex);
                if (m_failed) return m_error;
                return std::nullopt;
            }

            // Writes what's still queued and closes the file.
            Result<> finish() {
                this->stopWorker();
                std::lock_guard lock(m_mutex);
                if (m_failed) return Err(m_error);
                return Ok();
            }

        private:
            static constexpr size_t MAX_QUEUED = 3;

            EncoderOptions m_opt;
            std::thread m_thread;
            std::mutex m_mutex;
            std::condition_variable m_hasWork;
            std::condition_variable m_canPush;
            std::deque<Frame> m_queue;
            std::vector<std::vector<uint8_t>> m_spare;
            bool m_stopping = false;
            bool m_failed = false;
            std::string m_error;

            // used by the worker thread only
            ComPtr<IMFSinkWriter> m_writer;
            DWORD m_videoStream = 0;
            DWORD m_audioStream = 0;
            uint64_t m_videoFrames = 0;
            uint64_t m_audioFrames = 0;
            // the last picture, in NV12, for frames that repeat it
            std::vector<uint8_t> m_lastPicture;

            explicit Encoder(EncoderOptions options) : m_opt(std::move(options)) {}

            void stopWorker() {
                {
                    std::lock_guard lock(m_mutex);
                    m_stopping = true;
                }
                m_hasWork.notify_all();
                if (m_thread.joinable()) m_thread.join();
            }

            void fail(std::string message) {
                std::lock_guard lock(m_mutex);
                if (!m_failed) {
                    m_failed = true;
                    m_error = std::move(message);
                }
                m_canPush.notify_all();
            }

            void removeFile() {
                std::error_code ec;
                std::filesystem::remove(m_opt.file, ec);
            }

            void run(std::promise<std::string>& ready) {
                HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                HRESULT mf = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
                std::string setupError;
                if (FAILED(mf)) {
                    setupError = fmt::format("Windows' video encoder couldn't start ({})", hresultText(mf));
                }
                else {
                    setupError = this->setup(m_opt.gpu);
                    if (!setupError.empty() && m_opt.gpu) {
                        // some GPU encoders turn the format down; the built-in one takes it
                        m_writer.Reset();
                        this->removeFile();
                        setupError = this->setup(false);
                    }
                }
                if (!setupError.empty()) {
                    m_writer.Reset();
                    this->removeFile();
                    if (SUCCEEDED(mf)) MFShutdown();
                    if (SUCCEEDED(com)) CoUninitialize();
                    ready.set_value(setupError);
                    return;
                }
                ready.set_value("");

                bool ok = true;
                while (true) {
                    Frame frame;
                    {
                        std::unique_lock lock(m_mutex);
                        m_hasWork.wait(lock, [this] { return !m_queue.empty() || m_stopping; });
                        if (m_queue.empty()) break;
                        frame = std::move(m_queue.front());
                        m_queue.pop_front();
                        m_canPush.notify_one();
                    }
                    if (ok) {
                        auto error = this->write(frame);
                        if (!error.empty()) {
                            ok = false;
                            this->fail(error);
                        }
                    }
                    std::lock_guard lock(m_mutex);
                    if (m_spare.size() <= MAX_QUEUED) m_spare.push_back(std::move(frame.pixels));
                }

                if (ok) {
                    HRESULT hr = m_writer->Finalize();
                    if (FAILED(hr)) this->fail(fmt::format("Couldn't finish the video file ({})", hresultText(hr)));
                }
                m_writer.Reset();
                MFShutdown();
                if (SUCCEEDED(com)) CoUninitialize();
            }

            std::string setup(bool gpu) {
                m_videoFrames = 0;
                m_audioFrames = 0;

                ComPtr<IMFAttributes> attributes;
                REPLAY_TRY_HR(MFCreateAttributes(&attributes, 2), "Couldn't set up the encoder");
                REPLAY_TRY_HR(attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, gpu ? TRUE : FALSE), "Couldn't set up the encoder");
                REPLAY_TRY_HR(attributes->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4), "Couldn't set up the encoder");
                REPLAY_TRY_HR(
                    MFCreateSinkWriterFromURL(m_opt.file.c_str(), nullptr, attributes.Get(), &m_writer),
                    "Couldn't create the video file"
                );

                UINT32 const width = static_cast<UINT32>(m_opt.width);
                UINT32 const height = static_cast<UINT32>(m_opt.height);
                UINT32 const fps = static_cast<UINT32>(m_opt.fps);

                // H.264 out
                ComPtr<IMFMediaType> videoOut;
                REPLAY_TRY_HR(MFCreateMediaType(&videoOut), "Couldn't set up the video");
                videoOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                videoOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
                videoOut->SetUINT32(MF_MT_AVG_BITRATE, m_opt.bitrate);
                videoOut->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
                videoOut->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
                videoOut->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
                videoOut->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
                MFSetAttributeSize(videoOut.Get(), MF_MT_FRAME_SIZE, width, height);
                MFSetAttributeRatio(videoOut.Get(), MF_MT_FRAME_RATE, fps, 1);
                MFSetAttributeRatio(videoOut.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
                REPLAY_TRY_HR(
                    m_writer->AddStream(videoOut.Get(), &m_videoStream),
                    fmt::format("The H.264 encoder can't make a {}x{} video at {} FPS", width, height, fps)
                );

                // NV12 in
                ComPtr<IMFMediaType> videoIn;
                REPLAY_TRY_HR(MFCreateMediaType(&videoIn), "Couldn't set up the video");
                videoIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                videoIn->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
                videoIn->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
                videoIn->SetUINT32(MF_MT_DEFAULT_STRIDE, width);
                videoIn->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
                videoIn->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
                videoIn->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
                MFSetAttributeSize(videoIn.Get(), MF_MT_FRAME_SIZE, width, height);
                MFSetAttributeRatio(videoIn.Get(), MF_MT_FRAME_RATE, fps, 1);
                MFSetAttributeRatio(videoIn.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
                REPLAY_TRY_HR(
                    m_writer->SetInputMediaType(m_videoStream, videoIn.Get(), nullptr),
                    fmt::format("The H.264 encoder won't take a {}x{} picture", width, height)
                );

                if (m_opt.audioRate > 0) {
                    UINT32 const rate = static_cast<UINT32>(m_opt.audioRate);

                    // AAC out, 192 kbps
                    ComPtr<IMFMediaType> audioOut;
                    REPLAY_TRY_HR(MFCreateMediaType(&audioOut), "Couldn't set up the sound");
                    audioOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                    audioOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
                    audioOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
                    audioOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
                    audioOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
                    audioOut->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000);
                    REPLAY_TRY_HR(m_writer->AddStream(audioOut.Get(), &m_audioStream), "The AAC encoder couldn't start");

                    // 16-bit stereo PCM in
                    ComPtr<IMFMediaType> audioIn;
                    REPLAY_TRY_HR(MFCreateMediaType(&audioIn), "Couldn't set up the sound");
                    audioIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                    audioIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
                    audioIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
                    audioIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
                    audioIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
                    audioIn->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
                    audioIn->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, rate * 4);
                    audioIn->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
                    REPLAY_TRY_HR(
                        m_writer->SetInputMediaType(m_audioStream, audioIn.Get(), nullptr),
                        "The AAC encoder won't take the song"
                    );
                }

                REPLAY_TRY_HR(m_writer->BeginWriting(), "The encoder couldn't start writing");
                return "";
            }

            std::string writeSample(DWORD stream, ComPtr<IMFMediaBuffer> const& buffer, LONGLONG start, LONGLONG end) {
                ComPtr<IMFSample> sample;
                REPLAY_TRY_HR(MFCreateSample(&sample), "Out of memory");
                REPLAY_TRY_HR(sample->AddBuffer(buffer.Get()), "Out of memory");
                sample->SetSampleTime(start);
                sample->SetSampleDuration(end - start);
                REPLAY_TRY_HR(m_writer->WriteSample(stream, sample.Get()), "The encoder stopped working");
                return "";
            }

            static constexpr uint64_t SECOND = 10'000'000; // Media Foundation time is in 100 ns units

            // One video frame showing the NV12 picture `picture`.
            std::string writePicture(std::vector<uint8_t> const& picture) {
                auto const fps = static_cast<uint64_t>(m_opt.fps);
                auto const size = static_cast<DWORD>(picture.size());
                ComPtr<IMFMediaBuffer> video;
                REPLAY_TRY_HR(MFCreateMemoryBuffer(size, &video), "Out of memory for the video");
                BYTE* data = nullptr;
                REPLAY_TRY_HR(video->Lock(&data, nullptr, nullptr), "Out of memory for the video");
                std::memcpy(data, picture.data(), size);
                video->Unlock();
                video->SetCurrentLength(size);
                auto error = this->writeSample(
                    m_videoStream, video,
                    static_cast<LONGLONG>(m_videoFrames * SECOND / fps),
                    static_cast<LONGLONG>((m_videoFrames + 1) * SECOND / fps)
                );
                if (!error.empty()) return error;
                m_videoFrames++;
                return "";
            }

            std::string write(Frame const& frame) {
                std::string error;
                if (!m_lastPicture.empty()) {
                    for (uint32_t i = 0; i < frame.repeatPrevious; i++) {
                        error = this->writePicture(m_lastPicture);
                        if (!error.empty()) return error;
                    }
                }
                m_lastPicture.resize(size_t(m_opt.width) * size_t(m_opt.height) * 3 / 2);
                bgraToNV12(frame.pixels.data(), m_lastPicture.data(), m_opt.width, m_opt.height);
                for (uint32_t i = 0; i < frame.copies; i++) {
                    error = this->writePicture(m_lastPicture);
                    if (!error.empty()) return error;
                }

                if (m_opt.audioRate > 0 && !frame.audio.empty()) {
                    auto const rate = static_cast<uint64_t>(m_opt.audioRate);
                    auto const bytes = static_cast<DWORD>(frame.audio.size() * sizeof(int16_t));
                    uint64_t const count = frame.audio.size() / 2;
                    ComPtr<IMFMediaBuffer> audio;
                    REPLAY_TRY_HR(MFCreateMemoryBuffer(bytes, &audio), "Out of memory for the sound");
                    BYTE* pcm = nullptr;
                    REPLAY_TRY_HR(audio->Lock(&pcm, nullptr, nullptr), "Out of memory for the sound");
                    std::memcpy(pcm, frame.audio.data(), bytes);
                    audio->Unlock();
                    audio->SetCurrentLength(bytes);
                    error = this->writeSample(
                        m_audioStream, audio,
                        static_cast<LONGLONG>(m_audioFrames * SECOND / rate),
                        static_cast<LONGLONG>((m_audioFrames + count) * SECOND / rate)
                    );
                    if (!error.empty()) return error;
                    m_audioFrames += count;
                }
                return "";
            }
        };

        #undef REPLAY_TRY_HR

        // ---------------------------------------------------------------- state

        enum class Kind { Replay, Screen };

        struct State {
            bool pending = false;
            bool active = false;
            Kind kind = Kind::Replay;
            int fps = 60;
            int width = 0;
            int height = 0;
            // video frames written (or filled in) so far
            uint64_t frames = 0;
            uint64_t audioWritten = 0;
            int audioRate = 0;
            std::unique_ptr<Encoder> encoder;
            std::filesystem::path file;

            // replay videos: the game just took a fixed step, so the next picture is a frame
            bool stepped = false;
            // stop after this many frames (0 = not decided yet)
            uint64_t stopAt = 0;
            bool songMissing = false;
            std::unique_ptr<Music> music;

            // screen recordings
            bool clockStarted = false;
            std::chrono::steady_clock::time_point started;
            bool soundMissing = false;
            std::unique_ptr<GameSound> sound;
        };

        State& state() {
            static State instance;
            return instance;
        }

        int settingInt(char const* key, int low, int high) {
            auto value = Mod::get()->getSettingValue<int64_t>(key);
            return static_cast<int>(std::clamp<int64_t>(value, low, high));
        }

        std::filesystem::path videoFolder() {
            std::filesystem::path base;
            PWSTR raw = nullptr;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, KF_FLAG_CREATE, nullptr, &raw)) && raw) {
                base = raw;
            }
            if (raw) CoTaskMemFree(raw);
            if (base.empty()) {
                std::error_code ec;
                base = std::filesystem::temp_directory_path(ec);
            }
            auto folder = base / L"Geometry Dash Replays";
            std::error_code ec;
            std::filesystem::create_directories(folder, ec);
            return folder;
        }

        std::filesystem::path newVideoFile(std::string name) {
            for (auto& c : name) {
                auto u = static_cast<unsigned char>(c);
                if (u < 32 || std::strchr("<>:\"/\\|?*", c)) c = '_';
            }
            if (name.empty()) name = "Geometry Dash";

            std::time_t now = std::time(nullptr);
            std::tm local{};
            localtime_s(&local, &now);
            char stamp[32] = {};
            std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H-%M-%S", &local);
            return videoFolder() / widen(fmt::format("{} {}.mp4", name, stamp));
        }

        // the level being played or edited, if any
        std::string currentName() {
            if (auto play = PlayLayer::get(); play && play->m_level) return play->m_level->m_levelName;
            if (auto editor = LevelEditorLayer::get(); editor && editor->m_level) return editor->m_level->m_levelName;
            return "Geometry Dash";
        }

        std::string songPath(GJGameLevel* level) {
            if (!level) return {};
            std::string name = level->getAudioFileName();
            if (name.empty()) return {};
            std::string full = CCFileUtils::sharedFileUtils()->fullPathForFilename(name.c_str(), false);
            return full.empty() ? name : full;
        }

        // the window's size in pixels, rounded down to even numbers for H.264
        bool windowSize(int& width, int& height) {
            auto view = CCDirector::sharedDirector()->getOpenGLView();
            if (!view) return false;
            auto size = view->getFrameSize();
            width = static_cast<int>(size.width) & ~1;
            height = static_cast<int>(size.height) & ~1;
            return width >= 16 && height >= 16;
        }

        EncoderOptions baseOptions(std::string const& name, int width, int height) {
            EncoderOptions options;
            options.file = newVideoFile(name);
            options.width = width;
            options.height = height;
            options.fps = settingInt("render-fps", 24, 240);
            options.bitrate = static_cast<uint32_t>(settingInt("render-bitrate", 2, 200)) * 1'000'000u;
            options.gpu = Mod::get()->getSettingValue<bool>("render-gpu");
            return options;
        }

        void showFile(std::filesystem::path const& file) {
            auto args = L"/select,\"" + file.wstring() + L"\"";
            ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
        }

        // Shown once the current frame is over; pauses a level so it doesn't run on behind
        // the message.
        void showLater(std::string title, std::string text, std::filesystem::path file = {}) {
            queueInMainThread([title = std::move(title), text = std::move(text), file = std::move(file)] {
                if (auto play = PlayLayer::get(); play && !play->m_isPaused && !play->m_hasCompletedLevel) {
                    play->pauseGame(false);
                }
                if (file.empty()) {
                    FLAlertLayer::create(title.c_str(), text, "OK")->show();
                    return;
                }
                createQuickPopup(title.c_str(), text, "OK", "Show file", 380.f, [file](FLAlertLayer*, bool show) {
                    if (show) showFile(file);
                });
            });
        }

        void showError(std::string const& message) {
            showLater("Video failed", message);
        }

        void readScreen(Frame& frame, int width, int height) {
            frame.pixels.resize(size_t(width) * size_t(height) * 4);
            GLint framebuffer = 0;
            glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
            if (framebuffer != 0) glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glPixelStorei(GL_PACK_ALIGNMENT, 4);
            glReadPixels(0, 0, width, height, GL_BGRA, GL_UNSIGNED_BYTE, frame.pixels.data());
            if (framebuffer != 0) glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(framebuffer));
        }

        void captureReplayFrame() {
            auto& s = state();
            if (!s.stepped) return;
            s.stepped = false;

            Frame frame;
            frame.pixels = s.encoder->takeBuffer();
            readScreen(frame, s.width, s.height);

            if (s.music) {
                uint64_t target = (s.frames + 1) * static_cast<uint64_t>(s.audioRate) / static_cast<uint64_t>(s.fps);
                auto count = static_cast<size_t>(target - s.audioWritten);
                frame.audio.resize(count * 2);
                s.music->read(frame.audio.data(), count);
                s.audioWritten = target;
            }

            s.encoder->push(std::move(frame));
            s.frames++;
            if (s.stopAt && s.frames >= s.stopAt) finish(EndReason::Finished);
        }

        void captureScreenFrame() {
            auto& s = state();
            auto now = std::chrono::steady_clock::now();
            if (!s.clockStarted) {
                // half a frame in, so small hiccups don't land a picture on the wrong frame
                s.started = now - std::chrono::microseconds(500'000 / s.fps);
                s.clockStarted = true;
            }
            double elapsed = std::chrono::duration<double>(now - s.started).count();
            auto target = static_cast<uint64_t>(elapsed * s.fps);
            // the game draws faster than the video's FPS: this picture isn't needed
            if (target < s.frames) return;

            Frame frame;
            frame.pixels = s.encoder->takeBuffer();
            if (s.frames == 0) {
                frame.copies = static_cast<uint32_t>(target + 1);
            }
            else {
                frame.repeatPrevious = static_cast<uint32_t>(target - s.frames);
            }
            readScreen(frame, s.width, s.height);

            if (s.audioRate > 0) {
                if (s.sound) s.sound->take(frame.audio);
                uint64_t have = s.audioWritten + frame.audio.size() / 2;
                auto expected = static_cast<uint64_t>(elapsed * s.audioRate);
                // if the sound stops coming (no sound device, a long load), fill in silence
                // so it stays in time with the picture
                if (have + static_cast<uint64_t>(s.audioRate / 4) < expected) {
                    frame.audio.resize(frame.audio.size() + size_t(expected - have) * 2, 0);
                }
                s.audioWritten += frame.audio.size() / 2;
            }

            s.encoder->push(std::move(frame));
            s.frames = target + 1;
        }
    }

    bool active() {
        return state().active;
    }

    bool replayActive() {
        auto& s = state();
        return s.active && s.kind == Kind::Replay;
    }

    bool pending() {
        return state().pending;
    }

    void request() {
        state().pending = true;
    }

    void cancelRequest() {
        state().pending = false;
    }

    void begin(PlayLayer* layer) {
        auto& s = state();
        s.pending = false;
        if (s.active || !layer) return;

        int width = 0, height = 0;
        if (!windowSize(width, height)) {
            showError("The game window is too small to record.");
            return;
        }
        auto name = layer->m_level ? std::string(layer->m_level->m_levelName) : std::string();
        auto options = baseOptions(name, width, height);

        bool wantSong = Mod::get()->getSettingValue<bool>("render-music");
        std::unique_ptr<Music> music;
        if (wantSong) {
            double offset = layer->m_levelSettings ? layer->m_levelSettings->m_songOffset : 0.0;
            // Each video frame shows the game one step after the frame before it, so the
            // song starts one frame in to stay in time with the picture.
            music = Music::open(songPath(layer->m_level), offset + 1.0 / options.fps);
        }
        options.audioRate = music ? music->rate() : 0;

        auto started = Encoder::start(options);
        if (started.isErr()) {
            showError(started.unwrapErr());
            return;
        }

        s = State{};
        s.kind = Kind::Replay;
        s.encoder = std::move(started).unwrap();
        s.music = std::move(music);
        s.file = options.file;
        s.fps = options.fps;
        s.width = width;
        s.height = height;
        s.audioRate = options.audioRate;
        s.songMissing = wantSong && !s.music;
        s.active = true;
        log::info("Replay video: {}x{} at {} FPS to {}", width, height, s.fps, narrow(s.file.wstring()));
    }

    void startScreen() {
        auto& s = state();
        if (s.active) return;
        s.pending = false;

        int width = 0, height = 0;
        if (!windowSize(width, height)) {
            showError("The game window is too small to record.");
            return;
        }
        auto options = baseOptions(currentName(), width, height);

        bool wantSound = Mod::get()->getSettingValue<bool>("record-sound");
        int mixRate = wantSound ? GameSound::mixRate() : 0;
        // the AAC encoder takes 44.1 or 48 kHz
        int outRate = mixRate <= 0 ? 0 : (mixRate == 44100 ? 44100 : 48000);
        options.audioRate = outRate;

        auto started = Encoder::start(options);
        if (started.isErr()) {
            showError(started.unwrapErr());
            return;
        }

        s = State{};
        s.kind = Kind::Screen;
        s.encoder = std::move(started).unwrap();
        if (outRate > 0) s.sound = GameSound::start(mixRate, outRate);
        s.file = options.file;
        s.fps = options.fps;
        s.width = width;
        s.height = height;
        s.audioRate = outRate;
        s.soundMissing = wantSound && !s.sound;
        s.active = true;
        log::info("Screen recording: {}x{} at {} FPS to {}", width, height, s.fps, narrow(s.file.wstring()));
    }

    void finish(EndReason reason) {
        auto& s = state();
        s.pending = false;
        if (!s.active) return;
        s.active = false;
        s.stepped = false;

        s.sound.reset();
        s.music.reset();
        auto encoder = std::move(s.encoder);
        Result<> result = Ok();
        if (encoder) result = encoder->finish();
        encoder.reset();

        auto file = s.file;
        if (result.isErr()) {
            std::error_code ec;
            std::filesystem::remove(file, ec);
            auto message = result.unwrapErr();
            log::error("Video failed: {}", message);
            if (Mod::get()->getSettingValue<bool>("render-gpu")) {
                message += "\nIf this keeps happening, turn off \"Use the GPU encoder\" in the mod's settings.";
            }
            showError(message);
            return;
        }

        uint64_t secs = s.frames / static_cast<uint64_t>(s.fps);
        auto fileName = narrow(file.filename().wstring());
        log::info("Video saved: {} ({} frames)", narrow(file.wstring()), s.frames);

        if (reason == EndReason::Quit) {
            Notification::create("Video saved to Videos\\Geometry Dash Replays", NotificationIcon::Success)->show();
            return;
        }

        std::string text = fmt::format(
            "<cy>{}</c>\n{}:{:02} long, in your <cg>Videos</c> folder under <cg>Geometry Dash Replays</c>.",
            fileName, secs / 60, secs % 60
        );
        if (reason == EndReason::Died) text += "\nThe replay died, so the video stops there.";
        if (s.songMissing) text += "\nThe level's song couldn't be read, so the video has no sound.";
        if (s.soundMissing) text += "\nThe game's sound couldn't be recorded, so the video is silent.";

        showLater("Video saved", text, file);
    }

    void onLevelComplete() {
        auto& s = state();
        if (!s.active || s.kind != Kind::Replay || s.stopAt) return;
        double extra = std::clamp(Mod::get()->getSettingValue<double>("render-extra"), 0.0, 30.0);
        s.stopAt = s.frames + static_cast<uint64_t>(extra * s.fps) + 1;
    }

    float stepTime() {
        return 1.f / static_cast<float>(state().fps);
    }

    void markStep() {
        state().stepped = true;
    }

    void captureIfReady() {
        auto& s = state();
        if (!s.active) return;
        if (s.encoder->error()) {
            finish(EndReason::Stopped);
            return;
        }
        if (s.kind == Kind::Replay) captureReplayFrame();
        else captureScreenFrame();
    }

    uint64_t seconds() {
        auto& s = state();
        if (!s.active) return 0;
        return s.frames / static_cast<uint64_t>(s.fps);
    }

    std::string progressText() {
        auto& s = state();
        if (!s.active) return {};
        uint64_t secs = seconds();
        if (s.kind == Kind::Screen) {
            return fmt::format("Recording the screen: {}:{:02} so far.", secs / 60, secs % 60);
        }
        return fmt::format("Rendering a video: {}:{:02} so far.", secs / 60, secs % 60);
    }
}

// While a replay video renders, every frame moves the game by exactly one video frame.
class $modify(RenderScheduler, CCScheduler) {
    void update(float dt) {
        if (replay::render::replayActive()) {
            auto play = PlayLayer::get();
            if (play && !play->m_isPaused) {
                replay::render::markStep();
                return CCScheduler::update(replay::render::stepTime());
            }
        }
        CCScheduler::update(dt);
    }
};

// Copy the finished picture just before it's shown, then draw the record button on top of
// it. Runs ahead of other mods' overlays, so they stay out of the video too.
class $modify(RenderView, CCEGLView) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("cocos2d::CCEGLView::swapBuffers", Priority::First);
    }

    void swapBuffers() {
        replay::render::captureIfReady();
        replay::overlay::draw();
        CCEGLView::swapBuffers();
    }
};
