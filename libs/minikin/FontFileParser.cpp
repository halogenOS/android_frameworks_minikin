/*
 * Copyright (C) 2021 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "minikin/FontFileParser.h"

#include <hb-ot.h>
#include <hb.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "MinikinInternal.h"
#include "minikin/Constants.h"

namespace minikin {

namespace {

class SafeFontBufferReader {
public:
    SafeFontBufferReader(const void* buffer, size_t size)
            : mBuffer(reinterpret_cast<const uint8_t*>(buffer)),
              mSize(size),
              mPos(0),
              mError(false) {}

    template <typename T>
    T readBE() {
        if (mError) return T();

        if ((mSize - mPos) < sizeof(T)) {
            mError = true;
            return T();
        }
        const T* data = reinterpret_cast<const T*>(mBuffer + mPos);
        mPos += sizeof(T);
        return *data;
    }

    uint16_t readU16() {
        if (mError) return 0;

        if ((mSize - mPos) < 2) {
            mError = true;
            return 0;
        }
        uint16_t out = ((uint32_t)mBuffer[mPos]) << 8 | ((uint32_t)mBuffer[mPos + 1]);
        mPos += 2;
        return out;
    };

    uint32_t readU32() {
        if (mError) return 0;

        if ((mSize - mPos) < 4) {
            mError = true;
            return 0;
        }

        uint32_t out = ((uint32_t)mBuffer[mPos]) << 24 | ((uint32_t)mBuffer[mPos + 1]) << 16 |
                       ((uint32_t)mBuffer[mPos + 2]) << 8 | ((uint32_t)mBuffer[mPos + 3]);
        mPos += 4;
        return out;
    };

    void seek(size_t pos) {
        if (mError) return;

        if (pos > mSize) {
            mError = true;
        } else {
            mPos = pos;
        }
    }

    size_t remaining() const {
        if (mError) return 0;
        return mSize - mPos;
    }

    bool error() const { return mError; }

private:
    const uint8_t* mBuffer;
    size_t mSize;
    size_t mPos;
    bool mError;
};

bool isPostScriptNameAllowedChar(char c) {
    // OpenType spec says only ASCII codes 33 to 126, ecept for the '[', ']', '(', ')', '{', '}',
    // '<', '>', '/', '%'.
    if (!(33 <= c && c <= 126)) {
        return false;
    }
    if (c == '[' || c == ']' || c == '(' || c == ')' || c == '{' || c == '}' || c == '<' ||
        c == '>' || c == '/' || c == '%') {
        return false;
    }

    return true;
}

std::optional<float> readOpticalMetric(hb_font_t* font, unsigned int upem, hb_ot_metrics_tag_t tag,
                                       hb_codepoint_t codepoint) {
    hb_position_t position = 0;
    if (!hb_ot_metrics_get_position(font, tag, &position) || position <= 0) {
        hb_codepoint_t glyph = 0;
        hb_glyph_extents_t extents = {};
        if (!hb_font_get_nominal_glyph(font, codepoint, &glyph) ||
            !hb_font_get_glyph_extents(font, glyph, &extents) || extents.y_bearing <= 0) {
            return std::nullopt;
        }
        position = extents.y_bearing;
    }
    return static_cast<float>(position) / static_cast<float>(upem);
}

}  // namespace

// static
bool FontFileParser::analyzeFontRevision(const uint8_t* head_data, size_t head_size,
                                         uint32_t* out) {
    SafeFontBufferReader reader(head_data, head_size);

    if (reader.remaining() < 8) {
        return false;  // At least head table has 8 bytes, for version and fontRevision
    }

    uint32_t majorVersion = reader.readU16();
    if (reader.error()) return false;
    uint32_t minorVersion = reader.readU16();
    if (reader.error()) return false;

    // Invalid head table header.
    if (majorVersion != 1 && minorVersion != 0) return false;

    *out = reader.readU32();
    if (reader.error()) return false;
    return true;
}

// static
bool FontFileParser::checkPSName(const std::string& psName) {
    if (psName.size() > 63) return false;

    for (auto c : psName) {
        if (!isPostScriptNameAllowedChar(c)) {
            return false;
        }
    }
    return true;
}

FontFileParser::FontFileParser(const void* buffer, size_t size, uint32_t index)
        : mFace(makeHbFace(buffer, size, index)) {}

FontFileParser::FontFileParser(const HbFaceUniquePtr& face)
        : mFace(hb_face_reference(face.get())) {}

FontFileParser::FontFileParser(const HbFontUniquePtr& font)
        : mFace(hb_face_reference(hb_font_get_face(font.get()))) {}

FontFileParser::~FontFileParser() {}

// static
HbFaceUniquePtr FontFileParser::makeHbFace(const void* buffer, size_t size, uint32_t index) {
    HbBlobUniquePtr blob(hb_blob_create(reinterpret_cast<const char*>(buffer), size,
                                        HB_MEMORY_MODE_READONLY, nullptr, nullptr));
    return HbFaceUniquePtr(hb_face_create(blob.get(), index));
}

std::optional<uint32_t> FontFileParser::getFontRevision() const {
    if (!mFace) return std::optional<uint32_t>();

    HbBlob headTable(mFace, MakeTag('h', 'e', 'a', 'd'));
    if (!headTable) return std::optional<uint32_t>();

    uint32_t out = 0;
    if (!analyzeFontRevision(headTable.get(), headTable.size(), &out)) {
        return std::optional<uint32_t>();
    }

    return out;
}

std::optional<std::string> FontFileParser::getPostScriptName() const {
    if (!mFace) return std::optional<std::string>();

    unsigned int size = 64;  // PostScript name is up to 63 characters.
    char buf[64] = {};

    uint32_t result = hb_ot_name_get_utf8(mFace.get(), HB_OT_NAME_ID_POSTSCRIPT_NAME,
                                          HB_LANGUAGE_INVALID, &size, buf);

    if (result == 0) {  // not found.
        return std::optional<std::string>();
    }

    std::string out(buf, size);

    if (!checkPSName(out)) {  // Contains invalid characters.
        return std::optional<std::string>();
    }

    return out;
}

std::optional<std::string> FontFileParser::getFamilyName() const {
    if (!mFace) return std::optional<std::string>();

    // Prefer the typographic (preferred) family name, ID 16, which groups all weights and
    // styles of a type family under one name (e.g. "Lato"). Fall back to the legacy font
    // family name, ID 1, which on multi-weight families may instead carry a per-style name
    // (e.g. "Lato Light"). Used as the clustering key for user-installed font variants.
    const hb_ot_name_id_t nameIds[] = {HB_OT_NAME_ID_TYPOGRAPHIC_FAMILY,
                                       HB_OT_NAME_ID_FONT_FAMILY};

    for (hb_ot_name_id_t nameId : nameIds) {
        unsigned int size = hb_ot_name_get_utf8(mFace.get(), nameId, HB_LANGUAGE_INVALID, nullptr,
                                                nullptr);
        if (size == 0) {  // not found.
            continue;
        }

        size += 1;  // for the terminating NUL hb_ot_name_get_utf8 writes.
        std::vector<char> buf(size);
        unsigned int copied = size;
        hb_ot_name_get_utf8(mFace.get(), nameId, HB_LANGUAGE_INVALID, &copied, buf.data());

        std::string out(buf.data(), copied);
        if (!out.empty()) {
            return out;
        }
    }

    return std::optional<std::string>();
}

std::optional<bool> FontFileParser::isPostScriptType1Font() const {
    if (!mFace) return std::optional<bool>();

    HbBlob cffTable(mFace, MakeTag('C', 'F', 'F', ' '));
    HbBlob cff2Table(mFace, MakeTag('C', 'F', 'F', '2'));
    return cffTable || cff2Table;
}

OpticalMetrics FontFileParser::getOpticalMetrics(const VariationSettings& axes) const {
    if (!mFace) return OpticalMetrics();

    const unsigned int upem = hb_face_get_upem(mFace.get());
    if (upem == 0) return OpticalMetrics();

    HbFontUniquePtr font(hb_font_create(mFace.get()));
    hb_ot_font_set_funcs(font.get());
    hb_font_set_scale(font.get(), upem, upem);
    std::vector<hb_variation_t> variations;
    variations.reserve(axes.size());
    for (const FontVariation& axis : axes) {
        variations.push_back({axis.axisTag, axis.value});
    }
    hb_font_set_variations(font.get(), variations.data(), variations.size());

    return OpticalMetrics{
            .xHeight = readOpticalMetric(font.get(), upem, HB_OT_METRICS_TAG_X_HEIGHT, 'x'),
            .capHeight = readOpticalMetric(font.get(), upem, HB_OT_METRICS_TAG_CAP_HEIGHT, 'H'),
    };
}

}  // namespace minikin
