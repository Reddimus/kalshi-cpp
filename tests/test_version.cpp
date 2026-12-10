// configure_file() writes kalshi::VERSION and its components from
// CMakeLists.txt's PROJECT_VERSION. If they drift apart, the substitution in
// version.hpp.in is broken. Equal to three joined integers also means the
// version is MAJOR.MINOR.PATCH.

#include <gtest/gtest.h>
#include <kalshi/kalshi.hpp>
#include <string>

TEST(VersionTest, ComponentsRoundTripToVersionString) {
	const std::string assembled = std::to_string(kalshi::VERSION_MAJOR) + "." +
								  std::to_string(kalshi::VERSION_MINOR) + "." +
								  std::to_string(kalshi::VERSION_PATCH);
	EXPECT_EQ(assembled, std::string(kalshi::VERSION));
}
