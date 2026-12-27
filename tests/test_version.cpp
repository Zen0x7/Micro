// SPDX-License-Identifier: AGPL-3.0-only
#include <gtest/gtest.h>
#include <micro/micro.hpp>

TEST(VersionTest, MacrosMatchProjectVersion)
{
    EXPECT_EQ(MICRO_MAJOR, 1);
    EXPECT_EQ(MICRO_MINOR, 0);
    EXPECT_EQ(MICRO_PATCH, 0);
}

TEST(VersionTest, GetVersionMatchesMacros)
{
    const micro::version_t value = micro::get_version();
    EXPECT_EQ(value.major, MICRO_MAJOR);
    EXPECT_EQ(value.minor, MICRO_MINOR);
    EXPECT_EQ(value.patch, MICRO_PATCH);
}