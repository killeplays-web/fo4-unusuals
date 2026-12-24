#include "../src/Core.h"
#include <cstdio>
#include <sstream>

static int failures = 0;
#define CHECK(x) if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); ++failures; }

int main()
{
	std::istringstream in("\xEF\xBB\xBF[effect]\r\n; note\r\n prefix = Burning Flames \r\nweight=2\r\nbad=x\r\n");
	const auto values = Core::Parse(in);
	CHECK(values.at("prefix") == "Burning Flames");
	CHECK(Core::Number(values, "weight", 1) == 2);
	CHECK(Core::Number(values, "bad", 7) == 7);

	const std::vector<Core::Effect> effects{
		{ "a", "Flames", "", "", 1 }, { "off", "Off", "", "", 0 }, { "b", "Burning Flames", "", "", 3 } };
	CHECK(Core::Pick(effects, 0.0F)->id == "a");
	CHECK(Core::Pick(effects, 0.3F)->id == "b");
	CHECK(Core::Pick(effects, 0.999F)->id == "b");
	CHECK(Core::Pick({}, 0.5F) == nullptr);
	CHECK(Core::Match(effects, "Burning Flames Bowler Hat")->id == "b");
	CHECK(Core::Match(effects, "Bowler Hat") == nullptr);
	CHECK(Core::Match(effects, "Flames") == nullptr);

	std::printf(failures ? "tests failed\n" : "all tests passed\n");
	return failures != 0;
}
