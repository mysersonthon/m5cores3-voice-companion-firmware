#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "cores3_expression_port.h"
#include "display/presentation_store.h"

namespace {

constexpr int kTileW = 320;
constexpr int kTileH = 240;
constexpr int kCols = 6;  // 3 emotions/row * 2 states (resting, speaking rms=0.75)
constexpr int kRows = 7;  // 7 * 3 = 21 emotions
constexpr int kPad = 4;
constexpr int kSheetW = kCols * kTileW + (kCols + 1) * kPad;
constexpr int kSheetH = kRows * kTileH + (kRows + 1) * kPad;

constexpr std::array<const char*, 21> kAll21Emotions = {{
    "neutral", "happy", "laughing", "funny", "sad", "angry", "crying",
    "loving", "embarrassed", "surprised", "shocked", "thinking", "winking", "cool",
    "relaxed", "delicious", "kissy", "confident", "sleepy", "silly", "confused",
}};

void PutRgb565Tile(std::vector<uint8_t>& sheet_rgb, int col, int row,
                    const std::vector<uint16_t>& tile) {
    const int dst_x0 = kPad + col * (kTileW + kPad);
    const int dst_y0 = kPad + row * (kTileH + kPad);
    for (int y = 0; y < kTileH; ++y) {
        for (int x = 0; x < kTileW; ++x) {
            const uint16_t px = tile[static_cast<size_t>(y) * kTileW + x];
            const uint8_t r = static_cast<uint8_t>(((px >> 11) * 255 + 15) / 31);
            const uint8_t g = static_cast<uint8_t>((((px >> 5) & 0x3F) * 255 + 31) / 63);
            const uint8_t b = static_cast<uint8_t>(((px & 0x1F) * 255 + 15) / 31);
            const size_t off =
                (static_cast<size_t>(dst_y0 + y) * kSheetW + static_cast<size_t>(dst_x0 + x)) * 3;
            sheet_rgb[off + 0] = r;
            sheet_rgb[off + 1] = g;
            sheet_rgb[off + 2] = b;
        }
    }
}

void WriteLe16(uint8_t* dst, uint16_t v) {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

void WriteLe32(uint8_t* dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

bool WriteBmp24(const char* out_path, int width, int height, const std::vector<uint8_t>& rgb) {
    const int row_stride = (width * 3 + 3) & ~3;
    const uint32_t image_size = static_cast<uint32_t>(row_stride) * static_cast<uint32_t>(height);
    const uint32_t file_size = 54u + image_size;

    uint8_t header[54] = {};
    // BITMAPFILEHEADER (14 bytes)
    header[0] = 'B';
    header[1] = 'M';
    WriteLe32(header + 2, file_size);
    WriteLe32(header + 10, 54u);
    // BITMAPINFOHEADER (40 bytes)
    WriteLe32(header + 14, 40u);
    WriteLe32(header + 18, static_cast<uint32_t>(width));
    WriteLe32(header + 22, static_cast<uint32_t>(height));  // positive = bottom-up
    WriteLe16(header + 26, 1u);   // planes
    WriteLe16(header + 28, 24u);  // 24-bit BGR uncompressed
    WriteLe32(header + 30, 0u);   // BI_RGB
    WriteLe32(header + 34, image_size);
    WriteLe32(header + 38, 2835u);  // ~72 DPI X
    WriteLe32(header + 42, 2835u);  // ~72 DPI Y

    std::ofstream ofs(out_path, std::ios::binary);
    if (!ofs) {
        return false;
    }
    ofs.write(reinterpret_cast<const char*>(header), sizeof(header));

    std::vector<uint8_t> row_buf(static_cast<size_t>(row_stride), 0);
    for (int y = height - 1; y >= 0; --y) {
        const size_t src_row = static_cast<size_t>(y) * static_cast<size_t>(width) * 3;
        for (int x = 0; x < width; ++x) {
            const size_t s = src_row + static_cast<size_t>(x) * 3;
            const size_t d = static_cast<size_t>(x) * 3;
            row_buf[d + 0] = rgb[s + 2];  // B
            row_buf[d + 1] = rgb[s + 1];  // G
            row_buf[d + 2] = rgb[s + 0];  // R
        }
        ofs.write(reinterpret_cast<const char*>(row_buf.data()),
                  static_cast<std::streamsize>(row_buf.size()));
    }
    return static_cast<bool>(ofs);
}

}  // namespace

int main(int argc, char** argv) {
    const char* out_path = (argc > 1) ? argv[1] : "build_host/v6_contact_sheet.bmp";

    // Dark slate background border (#1E222A) so each 320x240 black tile edge is clearly visible
    std::vector<uint8_t> sheet_rgb(static_cast<size_t>(kSheetW) * kSheetH * 3, 0);
    for (size_t i = 0; i < static_cast<size_t>(kSheetW) * kSheetH; ++i) {
        sheet_rgb[i * 3 + 0] = 30;
        sheet_rgb[i * 3 + 1] = 34;
        sheet_rgb[i * 3 + 2] = 42;
    }

    std::vector<uint16_t> tile(kTileW * kTileH, 0);
    for (size_t i = 0; i < kAll21Emotions.size(); ++i) {
        const int row = static_cast<int>(i) / 3;
        const int pair_col = (static_cast<int>(i) % 3) * 2;
        const char* emo = kAll21Emotions[i];

        for (int state = 0; state < 2; ++state) {
            const bool speaking = (state == 1);
            auto r = CreateV6FaceRenderer();
            FaceControlInput ctrl{};
            ctrl.activity_phase = speaking ? ActivityPhase::kSpeaking : ActivityPhase::kIdle;
            ctrl.mouth_rms_enabled = speaking;
            ctrl.speech_rms = speaking ? 0.75f : 0.0f;
            ctrl.SetEmotion(emo);
            r->ApplyControl(ctrl);

            std::fill(tile.begin(), tile.end(), 0);
            for (int step = 0; step < 25; ++step) {
                r->StepAndRender(20, tile.data(), kTileW, kTileH, nullptr);
            }
            PutRgb565Tile(sheet_rgb, pair_col + state, row, tile);
        }
    }

    if (!WriteBmp24(out_path, kSheetW, kSheetH, sheet_rgb)) {
        std::fprintf(stderr, "Failed writing BMP data to: %s\n", out_path);
        return 1;
    }
    std::printf("Wrote V6 21-emotion contact sheet (%dx%d) to %s\n", kSheetW, kSheetH, out_path);
    return 0;
}
