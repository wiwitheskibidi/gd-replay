// Rendering a replay to an .mp4 file.
//
// - While a video renders, CCScheduler::update always gets exactly one video frame of
//   time, so the game moves in even steps however fast or slow it really runs.
// - Right before each frame is shown (CCEGLView::swapBuffers) the picture is copied out
//   of the back buffer.
// - A worker thread converts it to NV12 and hands it to Windows' own H.264 encoder
//   (Media Foundation), so nothing has to be installed.
// - The level's song is decoded with GD's own FMOD and written as AAC next to the video.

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

        // ---------------------------------------------------------------- encoder

        struct Frame {
            // BGRA, bottom row first
            std::vector<uint8_t> pixels;
            // 16-bit stereo for the same stretch of time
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

            std::string write(Frame const& frame) {
                constexpr uint64_t SECOND = 10'000'000; // Media Foundation time is in 100 ns units
                auto const fps = static_cast<uint64_t>(m_opt.fps);

                auto const size = static_cast<DWORD>(size_t(m_opt.width) * size_t(m_opt.height) * 3 / 2);
                ComPtr<IMFMediaBuffer> video;
                REPLAY_TRY_HR(MFCreateMemoryBuffer(size, &video), "Out of memory for the video");
                BYTE* data = nullptr;
                REPLAY_TRY_HR(video->Lock(&data, nullptr, nullptr), "Out of memory for the video");
                bgraToNV12(frame.pixels.data(), data, m_opt.width, m_opt.height);
                video->Unlock();
                video->SetCurrentLength(size);
                auto error = this->writeSample(
                    m_videoStream, video,
                    static_cast<LONGLONG>(m_videoFrames * SECOND / fps),
                    static_cast<LONGLONG>((m_videoFrames + 1) * SECOND / fps)
                );
                if (!error.empty()) return error;
                m_videoFrames++;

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

        struct State {
            bool pending = false;
            bool active = false;
            // the game just took a fixed step, so the next picture drawn is a video frame
            bool stepped = false;
            int fps = 60;
            int width = 0;
            int height = 0;
            uint64_t frames = 0;
            // stop after this many frames (0 = not decided yet)
            uint64_t stopAt = 0;
            uint64_t audioWritten = 0;
            bool songMissing = false;
            std::unique_ptr<Encoder> encoder;
            std::unique_ptr<Music> music;
            std::filesystem::path file;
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

        std::filesystem::path newVideoFile(GJGameLevel* level) {
            std::string name = level ? std::string(level->m_levelName) : std::string();
            for (auto& c : name) {
                auto u = static_cast<unsigned char>(c);
                if (u < 32 || std::strchr("<>:\"/\\|?*", c)) c = '_';
            }
            if (name.empty()) name = "Level";

            std::time_t now = std::time(nullptr);
            std::tm local{};
            localtime_s(&local, &now);
            char stamp[32] = {};
            std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H-%M-%S", &local);
            return videoFolder() / widen(fmt::format("{} {}.mp4", name, stamp));
        }

        std::string songPath(GJGameLevel* level) {
            if (!level) return {};
            std::string name = level->getAudioFileName();
            if (name.empty()) return {};
            std::string full = CCFileUtils::sharedFileUtils()->fullPathForFilename(name.c_str(), false);
            return full.empty() ? name : full;
        }

        void showFile(std::filesystem::path const& file) {
            auto args = L"/select,\"" + file.wstring() + L"\"";
            ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
        }

        // Shown once the current frame is over; pauses the level so it doesn't run on
        // behind the message.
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
    }

    bool active() {
        return state().active;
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

        auto view = CCDirector::sharedDirector()->getOpenGLView();
        auto size = view->getFrameSize();
        // H.264 wants even sizes
        int width = static_cast<int>(size.width) & ~1;
        int height = static_cast<int>(size.height) & ~1;
        if (width < 16 || height < 16) {
            showError("The game window is too small to record.");
            return;
        }

        int fps = settingInt("render-fps", 24, 240);
        bool wantSong = Mod::get()->getSettingValue<bool>("render-music");
        std::unique_ptr<Music> music;
        if (wantSong) {
            double offset = layer->m_levelSettings ? layer->m_levelSettings->m_songOffset : 0.0;
            // Each video frame shows the game one frame after the step before it, so the
            // song runs one frame ahead to stay in time with the picture.
            music = Music::open(songPath(layer->m_level), offset + 1.0 / fps);
        }

        EncoderOptions options;
        options.file = newVideoFile(layer->m_level);
        options.width = width;
        options.height = height;
        options.fps = fps;
        options.bitrate = static_cast<uint32_t>(settingInt("render-bitrate", 2, 200)) * 1'000'000u;
        options.audioRate = music ? music->rate() : 0;
        options.gpu = Mod::get()->getSettingValue<bool>("render-gpu");

        auto started = Encoder::start(options);
        if (started.isErr()) {
            showError(started.unwrapErr());
            return;
        }

        s.encoder = std::move(started).unwrap();
        s.music = std::move(music);
        s.file = options.file;
        s.fps = fps;
        s.width = width;
        s.height = height;
        s.frames = 0;
        s.stopAt = 0;
        s.audioWritten = 0;
        s.stepped = false;
        s.songMissing = wantSong && !s.music;
        s.active = true;
        log::info("Rendering {}x{} at {} FPS to {}", width, height, fps, narrow(s.file.wstring()));
    }

    void finish(EndReason reason) {
        auto& s = state();
        s.pending = false;
        if (!s.active) return;
        s.active = false;
        s.stepped = false;

        auto encoder = std::move(s.encoder);
        s.music.reset();
        Result<> result = Ok();
        if (encoder) result = encoder->finish();
        encoder.reset();

        auto file = s.file;
        if (result.isErr()) {
            std::error_code ec;
            std::filesystem::remove(file, ec);
            auto message = result.unwrapErr();
            log::error("Video failed: {}", message);
            showError(message);
            return;
        }

        uint64_t seconds = s.frames / static_cast<uint64_t>(s.fps);
        auto fileName = narrow(file.filename().wstring());
        log::info("Video saved: {} ({} frames)", narrow(file.wstring()), s.frames);

        if (reason == EndReason::Quit) {
            Notification::create(
                fmt::format("Video saved to Videos\\Geometry Dash Replays"), NotificationIcon::Success
            )->show();
            return;
        }

        std::string text = fmt::format(
            "<cy>{}</c>\n{}:{:02} long, in your <cg>Videos</c> folder under <cg>Geometry Dash Replays</c>.",
            fileName, seconds / 60, seconds % 60
        );
        if (reason == EndReason::Died) text += "\nThe replay died, so the video stops there.";
        if (s.songMissing) text += "\nThe level's song couldn't be read, so the video has no sound.";

        showLater("Video saved", text, file);
    }

    void onLevelComplete() {
        auto& s = state();
        if (!s.active || s.stopAt) return;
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
        if (!s.active || !s.stepped) return;
        s.stepped = false;

        if (s.encoder->error()) {
            finish(EndReason::Stopped);
            return;
        }

        Frame frame;
        frame.pixels = s.encoder->takeBuffer();
        frame.pixels.resize(size_t(s.width) * size_t(s.height) * 4);

        GLint framebuffer = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
        if (framebuffer != 0) glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glReadPixels(0, 0, s.width, s.height, GL_BGRA, GL_UNSIGNED_BYTE, frame.pixels.data());
        if (framebuffer != 0) glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(framebuffer));

        if (s.music) {
            uint64_t target = (s.frames + 1) * static_cast<uint64_t>(s.music->rate()) / static_cast<uint64_t>(s.fps);
            auto count = static_cast<size_t>(target - s.audioWritten);
            frame.audio.resize(count * 2);
            s.music->read(frame.audio.data(), count);
            s.audioWritten = target;
        }

        s.encoder->push(std::move(frame));
        s.frames++;
        if (s.stopAt && s.frames >= s.stopAt) finish(EndReason::Finished);
    }

    std::string progressText() {
        auto& s = state();
        if (!s.active) return {};
        uint64_t seconds = s.frames / static_cast<uint64_t>(s.fps);
        return fmt::format("Rendering a video: {}:{:02} so far.", seconds / 60, seconds % 60);
    }
}

// While a video renders, every frame moves the game by exactly one video frame.
class $modify(RenderScheduler, CCScheduler) {
    void update(float dt) {
        if (replay::render::active()) {
            auto play = PlayLayer::get();
            if (play && !play->m_isPaused) {
                replay::render::markStep();
                return CCScheduler::update(replay::render::stepTime());
            }
        }
        CCScheduler::update(dt);
    }
};

// Grab the finished picture just before it's shown, ahead of other mods' overlays.
class $modify(RenderView, CCEGLView) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("cocos2d::CCEGLView::swapBuffers", Priority::First);
    }

    void swapBuffers() {
        replay::render::captureIfReady();
        CCEGLView::swapBuffers();
    }
};
