#pragma once

#include <cstring>
#include <functional>
#include <string_view>

#include "golpe.h"


// PackedEvent (summary of indexable data in a nostr event)
//   0: id (32)
//  32: pubkey (32)
//  64: created_at (8)
//  72: kind (8)
//  80: tags[] (variable)
//
// each tag:
//   0: tag char (1)
//   1: length (1)
//   2: value (variable)

struct PackedEventView {
    std::string_view buf;

    PackedEventView(const std::string &str) : buf(std::string_view(str)) {
        if (buf.size() < 80) throw hoytech::error("PackedEventView too short");
    }

    PackedEventView(std::string_view sv) : buf(sv) {
        if (buf.size() < 80) throw hoytech::error("PackedEventView too short");
    }

    std::string_view id() const {
        return buf.substr(0, 32);
    }

    std::string_view pubkey() const {
        return buf.substr(32, 32);
    }

    uint64_t created_at() const {
        return readUint64(64);
    }

    uint64_t kind() const {
        return readUint64(72);
    }

    void foreachTag(const std::function<bool(char, std::string_view)> &cb) const {
        std::string_view b = buf.substr(80);

        while (b.size() >= 2) {
            char tagName = b[0];
            size_t tagLen = (uint8_t)b[1];

            if (tagLen > b.size() - 2) break;

            bool ret = cb(tagName, b.substr(2, tagLen));
            if (!ret) break;
            b = b.substr(2 + tagLen);
        }
    }

  private:
    uint64_t readUint64(size_t offset) const {
        uint64_t v;
        ::memcpy(&v, buf.data() + offset, sizeof(v));
        return v;
    }
};

struct PackedEventTagBuilder {
    std::string buf;

    void add(char tagKey, std::string_view tagVal) {
        if (tagVal.size() > 255) throw hoytech::error("tagVal too long");

        buf += tagKey;
        buf += (unsigned char) tagVal.size();
        buf += tagVal;
    }
};

struct PackedEventBuilder {
    std::string buf;

    PackedEventBuilder(std::string_view id, std::string_view pubkey, uint64_t created_at, uint64_t kind, const PackedEventTagBuilder &tagBuilder) {
        if (id.size() != 32) throw hoytech::error("unexpected id size");
        if (pubkey.size() != 32) throw hoytech::error("unexpected pubkey size");

        buf.reserve(80 + tagBuilder.buf.size());

        buf += id;
        buf += pubkey;
        appendUint64(created_at);
        appendUint64(kind);
        buf += tagBuilder.buf;
    }

  private:
    void appendUint64(uint64_t v) {
        buf.append(reinterpret_cast<const char*>(&v), sizeof(v));
    }
};
