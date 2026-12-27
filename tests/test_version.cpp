// SPDX-License-Identifier: AGPL-3.0-only
#include <gtest/gtest.h>

#include <micro/version.hpp>

TEST(VersionTest, MacrosMatchProjectVersion)
{
    EXPECT_EQ(MICRO_MAJOR, 1);
    EXPECT_EQ(MICRO_MINOR, 0);
    EXPECT_EQ(MICRO_PATCH, 0);
}