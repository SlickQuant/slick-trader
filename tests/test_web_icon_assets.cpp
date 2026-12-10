// The dashboard's icon: the pages link it, the Windows icon holds the sizes a shortcut shows, and the
// setup script fetches that icon from the engine's root.

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>

namespace fs = std::filesystem;

namespace {

std::string read_text(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

// The unsigned little-endian integer of `count` bytes at `at`.
uint32_t read_le(const std::string& bytes, size_t at, size_t count) {
    uint32_t value = 0;
    for (size_t i = 0; i < count; ++i) {
        value |= static_cast<uint32_t>(static_cast<uint8_t>(bytes.at(at + i))) << (8 * i);
    }
    return value;
}

} // namespace

// The engine serves the pages at its root, so the links are relative to it.
TEST(WebIconAssetsTest, EachPageLinksIconsThatExist) {
    const fs::path static_dir = SLICK_TRADER_WEB_STATIC_DIR;
    for (const char* page : {"index.html", "tool.html"}) {
        const std::string html = read_text(static_dir / page);
        for (const char* icon : {"img/slick-trader-256.png"}) {
            EXPECT_NE(html.find(std::string("href=\"") + icon + "\""), std::string::npos) << page << " " << icon;
            EXPECT_TRUE(fs::exists(static_dir / icon)) << icon;
        }
    }
}

// A shortcut takes its icon from an .ico file: 6 bytes of header, then 16 per image.
TEST(WebIconAssetsTest, TheWindowsIconHoldsTheSizesAShortcutShows) {
    const std::string bytes = read_text(fs::path(SLICK_TRADER_WEB_STATIC_DIR) / "img/slick-trader.ico");
    ASSERT_GE(bytes.size(), 6u);
    EXPECT_EQ(read_le(bytes, 0, 2), 0u) << "reserved";
    EXPECT_EQ(read_le(bytes, 2, 2), 1u) << "an icon, not a cursor";
    const uint32_t count = read_le(bytes, 4, 2);

    constexpr std::string_view png_signature("\x89PNG\r\n\x1a\n", 8);
    std::set<uint32_t> sizes;
    for (uint32_t i = 0; i < count; ++i) {
        const size_t entry = 6 + 16 * size_t{i};
        ASSERT_LE(entry + 16, bytes.size());
        const uint32_t width = static_cast<uint8_t>(bytes[entry]);   // 0 means 256
        sizes.insert(width == 0 ? 256u : width);
        const size_t offset = read_le(bytes, entry + 12, 4);
        const size_t size = read_le(bytes, entry + 8, 4);
        ASSERT_LE(offset + size, bytes.size());
        EXPECT_EQ(std::string_view(bytes).substr(offset, 8), png_signature) << "image " << i << " is a PNG";
    }
    EXPECT_TRUE(sizes.count(16) && sizes.count(32) && sizes.count(48) && sizes.count(256));
}

// The shortcut's icon is the engine's, from its root, or the browser's when the engine can't say.
TEST(WebIconAssetsTest, TheSetupScriptFetchesTheWindowsIcon) {
    EXPECT_NE(read_text(SLICK_TRADER_WEB_SETUP_SCRIPT).find("/img/slick-trader.ico"), std::string::npos);
}
