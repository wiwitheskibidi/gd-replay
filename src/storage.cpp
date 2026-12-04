// Saving and loading replays: one small binary file per level in the mod's save folder.

#include "replay.hpp"

#include <Geode/utils/file.hpp>
#include <asp/fs.hpp>
#include <cctype>
#include <cstring>

using namespace geode::prelude;

namespace replay {
    namespace {
        constexpr char MAGIC[8] = {'G', 'D', 'R', 'E', 'P', 'L', 'A', 'Y'};
        constexpr uint32_t FORMAT_VERSION = 1;

        enum : uint8_t {
            FLAG_DOWN = 1,
            FLAG_PLAYER1 = 2,
            FLAG_SNAPSHOT = 4,
        };

        asp::fs::Path replayDir() {
            auto dir = Mod::get()->getSaveDir() / "replays";
            (void)file::createDirectoryAll(dir);
            return dir;
        }

        asp::fs::Path replayPath(GJGameLevel* level) {
            return replayDir() / (levelKey(level) + ".gdreplay");
        }

        class Writer {
        public:
            ByteVector bytes;

            template <class T>
            void put(T value) {
                auto start = bytes.size();
                bytes.resize(start + sizeof(T));
                std::memcpy(bytes.data() + start, &value, sizeof(T));
            }

            void putSnapshot(PlayerSnapshot const& s) {
                put(s.x);
                put(s.y);
                put(s.rotation);
                put(s.yVelocity);
                put(s.xVelocity);
            }
        };

        class Reader {
        public:
            ByteVector const& bytes;
            size_t pos = 0;
            bool failed = false;

            explicit Reader(ByteVector const& data) : bytes(data) {}

            template <class T>
            T get() {
                T value{};
                if (pos + sizeof(T) > bytes.size()) {
                    failed = true;
                    return value;
                }
                std::memcpy(&value, bytes.data() + pos, sizeof(T));
                pos += sizeof(T);
                return value;
            }

            PlayerSnapshot getSnapshot() {
                PlayerSnapshot s;
                s.x = get<float>();
                s.y = get<float>();
                s.rotation = get<float>();
                s.yVelocity = get<double>();
                s.xVelocity = get<double>();
                return s;
            }
        };
    }

    std::string levelKey(GJGameLevel* level) {
        int id = level->m_levelID.value();
        // 2 = a level from your own created levels, which has no online ID yet
        bool editorLevel = static_cast<int>(level->m_levelType) == 2;
        if (id > 0 && !editorLevel) return fmt::format("level-{}", id);

        std::string name;
        for (unsigned char c : std::string(level->m_levelName)) {
            name += std::isalnum(c) ? static_cast<char>(c) : '_';
        }
        if (name.empty()) name = "unnamed";
        return fmt::format("local-{}", name);
    }

    bool hasSaved(GJGameLevel* level) {
        return asp::fs::exists(replayPath(level));
    }

    Result<> save(GJGameLevel* level, Macro const& macro) {
        Writer w;
        for (char c : MAGIC) w.put(c);
        w.put(FORMAT_VERSION);
        w.put(static_cast<int32_t>(level->m_levelID.value()));
        w.put(macro.endFrame);
        w.put(static_cast<uint32_t>(macro.inputs.size()));
        for (auto const& in : macro.inputs) {
            uint8_t flags = 0;
            if (in.down) flags |= FLAG_DOWN;
            if (in.player1) flags |= FLAG_PLAYER1;
            if (in.hasSnapshot) flags |= FLAG_SNAPSHOT;
            w.put(in.frame);
            w.put(in.button);
            w.put(flags);
            if (in.hasSnapshot) {
                w.putSnapshot(in.p1);
                w.putSnapshot(in.p2);
            }
        }

        auto written = file::writeBinary(replayPath(level), w.bytes);
        if (written.isErr()) return Err(fmt::format("{}", written.unwrapErr()));
        return Ok();
    }

    Result<Macro> load(GJGameLevel* level) {
        auto read = file::readBinary(replayPath(level));
        if (read.isErr()) return Err(fmt::format("{}", read.unwrapErr()));
        auto bytes = std::move(read).unwrap();

        Reader r(bytes);
        for (char c : MAGIC) {
            if (r.get<char>() != c) return Err("This isn't a replay file");
        }
        auto version = r.get<uint32_t>();
        if (version != FORMAT_VERSION) return Err(fmt::format("Unknown replay version {}", version));
        (void)r.get<int32_t>(); // level ID, kept for people reading the files
        Macro macro;
        macro.endFrame = r.get<uint32_t>();
        auto count = r.get<uint32_t>();
        if (r.failed || count > 50'000'000) return Err("The replay file is damaged");

        macro.inputs.reserve(count);
        for (uint32_t i = 0; i < count; i++) {
            Input in;
            in.frame = r.get<uint32_t>();
            in.button = r.get<uint8_t>();
            auto flags = r.get<uint8_t>();
            in.down = flags & FLAG_DOWN;
            in.player1 = flags & FLAG_PLAYER1;
            in.hasSnapshot = flags & FLAG_SNAPSHOT;
            if (in.hasSnapshot) {
                in.p1 = r.getSnapshot();
                in.p2 = r.getSnapshot();
            }
            if (r.failed) return Err("The replay file is cut short");
            macro.inputs.push_back(in);
        }
        return Ok(std::move(macro));
    }

    void removeSaved(GJGameLevel* level) {
        (void)asp::fs::removeFile(replayPath(level));
    }
}
