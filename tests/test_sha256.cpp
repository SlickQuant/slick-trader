#include <gtest/gtest.h>

#include <slick-trader/utils/sha256.hpp>

#include <string>

using slick::trader::Sha256;
using slick::trader::hex_equal;

TEST(Sha256Test, KnownDigests) {
    EXPECT_EQ(Sha256::hash(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(Sha256::hash("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(Sha256::hash("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
}

TEST(Sha256Test, AMillionBytesAcrossManyBlocksAndUpdates) {
    Sha256 hasher;
    const std::string chunk(1000, 'a');
    for (int i = 0; i < 1000; ++i) {
        hasher.update(chunk.data(), chunk.size());
    }
    EXPECT_EQ(hasher.hex(), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(Sha256Test, ChunkingDoesNotChangeTheDigest) {
    const std::string text(1234, 'x');
    Sha256 hasher;
    size_t at = 0;
    for (size_t step : {1u, 63u, 64u, 65u, 500u}) {
        hasher.update(text.data() + at, step);
        at += step;
    }
    hasher.update(text.data() + at, text.size() - at);
    EXPECT_EQ(hasher.hex(), Sha256::hash(text));
}

TEST(Sha256Test, DigestsCompareIgnoringCase) {
    EXPECT_TRUE(hex_equal("ABCDEF0123", "abcdef0123"));
    EXPECT_FALSE(hex_equal("abcdef0123", "abcdef0124"));
    EXPECT_FALSE(hex_equal("abc", "abcd"));
}
