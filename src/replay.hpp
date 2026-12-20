#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <utility>

#include <matjson.hpp>

namespace framehud {
    struct ReplayEvent {
        uint64_t frame = 0;
        uint8_t button = 1; // 1 = jump, 2 = left, 3 = right
        bool player2 = false;
        bool down = true;
    };

    struct ReplayData {
        std::vector<ReplayEvent> inputs;
        double framerate = 240.0;
        bool platformer = false;
        uint64_t lastFrame = 0;
        uint64_t durationFrames = 0;
        std::string format;
        std::string author;
        std::string levelName;
        uint32_t levelID = 0;
    };

    inline matjson::Value firstValue(
        matjson::Value const& object,
        std::initializer_list<std::string_view> keys
    ) {
        for (auto key : keys) {
            auto value = object[std::string(key)];
            if (!value.isNull()) return value;
        }
        return {};
    }

    inline double jsonNumber(
        matjson::Value const& object,
        std::initializer_list<std::string_view> keys,
        double fallback
    ) {
        auto value = firstValue(object, keys);
        auto parsed = value.asDouble();
        return parsed ? parsed.unwrap() : fallback;
    }

    inline bool jsonBool(
        matjson::Value const& object,
        std::initializer_list<std::string_view> keys,
        bool fallback
    ) {
        auto value = firstValue(object, keys);
        auto parsed = value.asBool();
        return parsed ? parsed.unwrap() : fallback;
    }

    inline std::string jsonString(
        matjson::Value const& object,
        std::initializer_list<std::string_view> keys
    ) {
        auto value = firstValue(object, keys);
        auto parsed = value.asString();
        return parsed ? parsed.unwrap() : std::string{};
    }

    inline uint8_t jsonButton(matjson::Value const& value) {
        auto number = value.asInt();
        if (number) {
            const auto v = number.unwrap();
            if (v >= 1 && v <= 3) return static_cast<uint8_t>(v);
        }

        auto name = value.asString();
        if (name) {
            auto text = name.unwrap();
            std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            if (text == "jump" || text == "click" || text == "primary") return 1;
            if (text == "left") return 2;
            if (text == "right") return 3;
        }
        return 1;
    }

    inline bool parseJsonReplay(std::string_view text, ReplayData& output, std::string& error) {
        auto parsed = matjson::parse(text);
        if (!parsed) {
            error = "The selected file is not valid JSON.";
            return false;
        }

        auto root = parsed.unwrap();
        auto metadata = root["metadata"];
        if (!metadata.isObject()) metadata = root["meta"];

        output.format = "JSON";
        output.framerate = jsonNumber(root, {"framerate", "fps", "tps"}, 0.0);
        if (output.framerate <= 0.0) {
            output.framerate = jsonNumber(metadata, {"framerate", "fps", "tps"}, 240.0);
        }
        if (!std::isfinite(output.framerate) || output.framerate < 1.0 || output.framerate > 2000.0) {
            error = "The JSON replay has an invalid frame rate.";
            return false;
        }
        const double explicitDurationFrames = jsonNumber(
            root, {"durationFrames", "lengthFrames"},
            jsonNumber(metadata, {"durationFrames", "lengthFrames"}, 0.0)
        );
        const double durationSeconds = jsonNumber(
            root, {"durationSeconds"},
            jsonNumber(metadata, {"durationSeconds"}, 0.0)
        );
        if (std::isfinite(explicitDurationFrames) &&
            explicitDurationFrames > 0.0 && explicitDurationFrames <= 9.0e15) {
            output.durationFrames = static_cast<uint64_t>(std::llround(explicitDurationFrames));
        } else if (std::isfinite(durationSeconds) && durationSeconds > 0.0 &&
                   durationSeconds <= 1.0e12) {
            output.durationFrames = static_cast<uint64_t>(std::llround(durationSeconds * output.framerate));
        }

        output.platformer = jsonBool(root, {"platformer"}, jsonBool(metadata, {"platformer"}, false));
        output.author = jsonString(root, {"author", "creator"});
        if (output.author.empty()) output.author = jsonString(metadata, {"author", "creator"});
        output.levelName = jsonString(root, {"levelName", "level"});
        if (output.levelName.empty()) output.levelName = jsonString(metadata, {"levelName", "level"});
        output.levelID = static_cast<uint32_t>(std::max(0.0, jsonNumber(root, {"levelID", "levelId"}, 0.0)));

        matjson::Value list;
        if (root.isArray()) {
            list = root;
        } else {
            list = firstValue(root, {"inputs", "events", "macro", "clicks"});
            if (list.isNull() && root["data"].isObject()) {
                list = firstValue(root["data"], {"inputs", "events", "macro", "clicks"});
            }
            if (list.isNull() && root["replay"].isObject()) {
                list = firstValue(root["replay"], {"inputs", "events", "macro", "clicks"});
            }
        }

        auto array = list.asArray();
        if (!array || array.unwrap().empty()) {
            error = "No input events were found. Expected an 'inputs' or 'events' array.";
            return false;
        }
        if (array.unwrap().size() > 2'000'000) {
            error = "The replay contains too many input events.";
            return false;
        }

        for (auto const& raw : array.unwrap()) {
            ReplayEvent event;

            if (raw.isArray()) {
                auto values = raw.asArray();
                if (!values || values.unwrap().empty()) continue;
                auto const& row = values.unwrap();

                auto frame = row[0].asUInt();
                if (!frame) {
                    auto signedFrame = row[0].asInt();
                    if (!signedFrame || signedFrame.unwrap() < 0) continue;
                    event.frame = static_cast<uint64_t>(signedFrame.unwrap());
                } else {
                    event.frame = frame.unwrap();
                }

                if (row.size() > 1) event.button = jsonButton(row[1]);
                if (row.size() == 3) {
                    auto downFlag = row[2].asBool();
                    if (downFlag) event.down = downFlag.unwrap();
                } else if (row.size() > 3) {
                    auto playerFlag = row[2].asBool();
                    if (playerFlag) event.player2 = playerFlag.unwrap();
                    auto downFlag = row[3].asBool();
                    if (downFlag) event.down = downFlag.unwrap();
                }
            } else if (raw.isObject()) {
                const double frame = jsonNumber(raw, {"frame", "frameNumber", "tick", "f"}, -1.0);
                if (frame < 0.0 || frame > 9.0e15) continue;
                event.frame = static_cast<uint64_t>(frame);

                event.button = jsonButton(firstValue(raw, {"button", "btn", "key"}));
                event.player2 = jsonBool(raw, {"player2", "isPlayer2"}, false);
                const double player = jsonNumber(raw, {"player"}, 1.0);
                if (player == 2.0) event.player2 = true;

                event.down = jsonBool(raw, {"down", "pressed", "isDown"}, true);
                const auto action = jsonString(raw, {"action", "type"});
                if (action == "release" || action == "up") event.down = false;
                if (action == "press" || action == "down") event.down = true;
            } else {
                continue;
            }

            output.lastFrame = std::max(output.lastFrame, event.frame);
            output.inputs.push_back(event);
        }

        if (output.inputs.empty()) {
            error = "The JSON file was recognized, but it contains no usable input events.";
            return false;
        }

        std::stable_sort(output.inputs.begin(), output.inputs.end(), [](auto const& a, auto const& b) {
            return a.frame < b.frame;
        });
        output.durationFrames = std::max(output.durationFrames, output.lastFrame);
        return true;
    }

    class BinaryReader {
    public:
        explicit BinaryReader(std::span<uint8_t const> bytes) : m_bytes(bytes) {}

        bool readVar(uint64_t& value) {
            value = 0;
            for (unsigned i = 0; i < 10; ++i) {
                if (m_pos >= m_bytes.size()) return false;
                const uint8_t byte = m_bytes[m_pos++];
                if (i == 9 && (byte & 0xFE) != 0) return false;
                value |= static_cast<uint64_t>(byte & 0x7F) << (i * 7);
                if ((byte & 0x80) == 0) return true;
            }
            return false;
        }

        template <class T>
        bool readBigEndian(T& value) {
            if (m_bytes.size() - m_pos < sizeof(T)) return false;
            uint64_t bits = 0;
            for (size_t i = 0; i < sizeof(T); ++i) {
                bits = (bits << 8) | m_bytes[m_pos++];
            }
            if constexpr (sizeof(T) == 4) {
                const uint32_t raw = static_cast<uint32_t>(bits);
                value = std::bit_cast<T>(raw);
            } else if constexpr (sizeof(T) == 8) {
                value = std::bit_cast<T>(bits);
            } else {
                return false;
            }
            return true;
        }

        bool readByte(uint8_t& value) {
            if (m_pos >= m_bytes.size()) return false;
            value = m_bytes[m_pos++];
            return true;
        }

        bool readString(std::string& value) {
            uint64_t length = 0;
            if (!readVar(length) || length > 65536 || length > remaining()) return false;
            value.assign(reinterpret_cast<char const*>(m_bytes.data() + m_pos), static_cast<size_t>(length));
            m_pos += static_cast<size_t>(length);
            return true;
        }

        bool skip(uint64_t count) {
            if (count > remaining()) return false;
            m_pos += static_cast<size_t>(count);
            return true;
        }

        size_t remaining() const { return m_bytes.size() - m_pos; }

    private:
        std::span<uint8_t const> m_bytes;
        size_t m_pos = 0;
    };

    inline bool parseBinaryGDR(std::span<uint8_t const> bytes, ReplayData& output, std::string& error) {
        if (bytes.size() < 4 || std::memcmp(bytes.data(), "GDR", 3) != 0) {
            error = "Unrecognized binary replay header.";
            return false;
        }

        BinaryReader reader(bytes.subspan(3));
        uint64_t version = 0;
        std::string inputTag, author, description, botName, levelName;
        float duration = 0.f;
        double framerate = 240.0;
        uint64_t gameVersion = 0, seed = 0, coins = 0, botVersion = 0, levelID = 0;
        uint8_t ldm = 0, platformer = 0;
        uint64_t extensionSize = 0, deathCount = 0, inputCount = 0, p1InputCount = 0;

        if (!reader.readVar(version) || version == 0 || version > 2 ||
            !reader.readString(inputTag) ||
            !reader.readString(author) ||
            !reader.readString(description) ||
            !reader.readBigEndian(duration) ||
            !reader.readVar(gameVersion) ||
            !reader.readBigEndian(framerate) ||
            !reader.readVar(seed) ||
            !reader.readVar(coins) ||
            !reader.readByte(ldm) ||
            !reader.readByte(platformer) ||
            !reader.readString(botName) ||
            !reader.readVar(botVersion) ||
            !reader.readVar(levelID) ||
            !reader.readString(levelName) ||
            !reader.readVar(extensionSize) ||
            !reader.skip(extensionSize)) {
            error = "The GDR header or metadata is truncated or unsupported.";
            return false;
        }

        if (!std::isfinite(framerate) || framerate < 1.0 || framerate > 2000.0) {
            error = "The GDR replay contains an invalid frame rate.";
            return false;
        }
        if (std::isfinite(duration) && duration > 0.f) {
            const double frames = static_cast<double>(duration) * framerate;
            if (std::isfinite(frames) && frames <= 9.0e15) {
                output.durationFrames = static_cast<uint64_t>(std::llround(frames));
            }
        }
        if (!reader.readVar(deathCount) || deathCount > 2'000'000) {
            error = "The GDR death-frame section is invalid.";
            return false;
        }
        uint64_t ignoredDeathFrame = 0;
        for (uint64_t i = 0, frame = 0; i < deathCount; ++i) {
            uint64_t delta = 0;
            if (!reader.readVar(delta)) {
                error = "The GDR death-frame section is truncated.";
                return false;
            }
            if (delta > UINT64_MAX - frame) {
                error = "The GDR death-frame data overflows its frame counter.";
                return false;
            }
            frame += delta;
            ignoredDeathFrame = frame;
        }
        (void)ignoredDeathFrame;

        if (!reader.readVar(inputCount) || inputCount == 0 || inputCount > 2'000'000 ||
            !reader.readVar(p1InputCount) || p1InputCount > inputCount) {
            error = "The GDR input section is invalid.";
            return false;
        }

        output.format = version >= 2 ? "GDR / GDR2" : "GDR (early)";
        output.framerate = framerate;
        output.platformer = platformer != 0;
        output.author = std::move(author);
        output.levelName = std::move(levelName);
        output.levelID = static_cast<uint32_t>(std::min<uint64_t>(levelID, UINT32_MAX));
        output.inputs.reserve(static_cast<size_t>(inputCount));
        uint64_t playerFrames[2] = {0, 0};

        for (uint64_t index = 0; index < inputCount; ++index) {
            uint64_t packed = 0;
            if (!reader.readVar(packed)) {
                error = "The GDR input data is truncated.";
                return false;
            }

            const bool player2 = index >= p1InputCount;
            const uint8_t down = static_cast<uint8_t>(packed & 1);
            const uint8_t button = output.platformer
                ? static_cast<uint8_t>((packed >> 1) & 3)
                : 1;
            const uint64_t delta = output.platformer ? (packed >> 3) : (packed >> 1);

            const size_t playerIndex = player2 ? 1 : 0;
            if (delta > UINT64_MAX - playerFrames[playerIndex]) {
                error = "The GDR input frame data overflows its frame counter.";
                return false;
            }
            playerFrames[playerIndex] += delta;
            if (playerFrames[playerIndex] > 9'000'000'000'000'000ULL) {
                error = "The GDR replay contains an unreasonable frame number.";
                return false;
            }

            // In platformer replays button 0 is the "none" value, not jump.
            if (output.platformer && button == 0) {
                if (!inputTag.empty()) {
                    uint64_t inputExtensionSize = 0;
                    if (!reader.readVar(inputExtensionSize) || !reader.skip(inputExtensionSize)) {
                        error = "The GDR input extension data is truncated.";
                        return false;
                    }
                }
                continue;
            }

            ReplayEvent event;
            event.frame = playerFrames[playerIndex];
            event.button = button;
            event.player2 = player2;
            event.down = down != 0;
            output.lastFrame = std::max(output.lastFrame, event.frame);
            output.inputs.push_back(event);

            if (!inputTag.empty()) {
                uint64_t inputExtensionSize = 0;
                if (!reader.readVar(inputExtensionSize) || !reader.skip(inputExtensionSize)) {
                    error = "The GDR input extension data is truncated.";
                    return false;
                }
            }
        }

        // Keep frame accumulators local to this import.
        // Sorting merges player 1 and player 2 streams into chronological order.
        std::stable_sort(output.inputs.begin(), output.inputs.end(), [](auto const& a, auto const& b) {
            return a.frame < b.frame;
        });
        output.durationFrames = std::max(output.durationFrames, output.lastFrame);
        return true;
    }

    inline bool parseReplay(
        std::span<uint8_t const> bytes,
        ReplayData& output,
        std::string& error
    ) {
        if (bytes.empty()) {
            error = "The selected replay file is empty.";
            return false;
        }
        if (bytes.size() > 64 * 1024 * 1024) {
            error = "Replay files larger than 64 MB are not accepted.";
            return false;
        }

        size_t first = 0;
        while (first < bytes.size() && std::isspace(bytes[first])) ++first;
        if (first < bytes.size() && (bytes[first] == '{' || bytes[first] == '[')) {
            const std::string text(reinterpret_cast<char const*>(bytes.data()), bytes.size());
            return parseJsonReplay(text, output, error);
        }

        return parseBinaryGDR(bytes, output, error);
    }
}
