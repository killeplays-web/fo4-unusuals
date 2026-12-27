#pragma once
// Pure logic with no game dependencies, so it can be tested on any machine.
#include <algorithm>
#include <compare>
#include <cstdint>
#include <cstdlib>
#include <istream>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace Core
{
	using Values = std::map<std::string, std::string>;

	struct Effect
	{
		std::string id, prefix, mesh, node;
		float       weight{ 1.0F };
		float       valueTier{ 0.5F };  // 0 = plainest effect, 1 = best
	};

	inline std::string Trim(std::string_view a_text)
	{
		const auto first = a_text.find_first_not_of(" \t\r\n");
		if (first == std::string_view::npos) {
			return {};
		}
		const auto last = a_text.find_last_not_of(" \t\r\n");
		return std::string(a_text.substr(first, last - first + 1));
	}

	// key=value lines; blank lines, [sections] and ; or # comments are ignored.
	inline Values Parse(std::istream& a_in)
	{
		Values      values;
		std::string line;
		while (std::getline(a_in, line)) {
			if (line.starts_with("\xEF\xBB\xBF")) {
				line.erase(0, 3);
			}
			line = Trim(line);
			const auto split = line.find('=');
			if (line.empty() || line[0] == ';' || line[0] == '#' || split == std::string::npos) {
				continue;
			}
			values[Trim(line.substr(0, split))] = Trim(line.substr(split + 1));
		}
		return values;
	}

	inline float Number(const Values& a_values, const std::string& a_key, float a_default)
	{
		const auto it = a_values.find(a_key);
		if (it == a_values.end()) {
			return a_default;
		}
		char*       end = nullptr;
		const float result = std::strtof(it->second.c_str(), &end);
		return end == it->second.c_str() ? a_default : result;
	}

	// a_roll is in [0, 1). Returns nullptr if nothing has a positive weight.
	inline const Effect* Pick(const std::vector<Effect>& a_effects, float a_roll)
	{
		float total = 0.0F;
		for (const auto& effect : a_effects) {
			total += effect.weight > 0.0F ? effect.weight : 0.0F;
		}
		float         point = a_roll * total;
		const Effect* last = nullptr;
		for (const auto& effect : a_effects) {
			if (effect.weight <= 0.0F) {
				continue;
			}
			last = &effect;
			if (point < effect.weight) {
				return last;
			}
			point -= effect.weight;
		}
		return last;
	}

	// Fallout 4 reserves FFxxxxxx FormIDs for runtime-generated references (for
	// example, inventory items dropped into the world). Static plugin/game
	// references have IDs below this range and are eligible for world rolls.
	inline bool IsGeneratedReferenceID(std::uint32_t a_formID)
	{
		return a_formID >= 0xFF000000u;
	}

	inline std::string ApplyPrefix(std::string_view a_name, const Effect* a_effect)
	{
		if (a_effect && !a_effect->prefix.empty()) {
			return "* " + a_effect->prefix + " " + std::string(a_name);
		}
		return std::string(a_name);
	}

	// Caps added to a hat with an effect. The hat's own value and the effect's
	// tier each decide half of the distance between a_min and a_max.
	inline std::int32_t ValueBonus(std::int32_t a_hatValue, float a_tier, std::int32_t a_min, std::int32_t a_max, float a_hatValueForMax)
	{
		const auto unit = [](float v) { return v > 0.0F ? (v < 1.0F ? v : 1.0F) : 0.0F; };
		const float hat = a_hatValueForMax > 0.0F ? unit(static_cast<float>(a_hatValue) / a_hatValueForMax) : 0.0F;
		const float share = 0.5F * hat + 0.5F * unit(a_tier);
		return a_min + static_cast<std::int32_t>(static_cast<float>(a_max - a_min) * share + 0.5F);
	}

	// Finds which effect a saved item name belongs to (longest prefix wins).
	inline const Effect* Match(const std::vector<Effect>& a_effects, std::string_view a_name)
	{
		// Keep names written by 0.3.x readable without renaming existing saves.
		if (a_name.starts_with("* ")) {
			a_name.remove_prefix(2);
		}
		const Effect* best = nullptr;
		for (const auto& effect : a_effects) {
			const auto size = effect.prefix.size();
			if (size && a_name.size() > size && a_name.starts_with(effect.prefix) && a_name[size] == ' ' &&
				(!best || size > best->prefix.size())) {
				best = &effect;
			}
		}
		return best;
	}

	// A game's native unique ID, when present, belongs to its own stack.
	// Truly identical untagged units share a count within the same owner.
	struct StackKey
	{
		std::uint32_t armor{}, base{}, unique{};
		auto operator<=>(const StackKey&) const = default;
	};
	using Counts = std::map<StackKey, std::uint32_t>;
	using Totals = std::map<std::uint32_t, std::uint32_t>;

	struct Stock
	{
		Counts plain;
		Totals resetDays;

		void ObserveRestock(const Totals& days)
		{
			for (const auto& [faction, day] : days) {
				const auto prev = resetDays.find(faction);
				if (prev != resetDays.end() && prev->second != day) {
					plain.clear();
					break;
				}
			}
			resetDays = days;
		}
	};

	// Consume each saved miss or sale at most once across all matching stacks.
	inline std::uint32_t Consume(std::uint32_t& credit, std::uint32_t count)
	{
		const auto used = std::min(credit, count);
		credit -= used;
		return used;
	}

	struct UnitResult
	{
		std::uint32_t attempted{}, won{};
		bool writeFailed{};
	};

	// Unit zero represents the equipped copy when a stack is worn. Only a
	// winning unit may split. A miss leaves all unprocessed units untouched.
	template <class Random, class Write>
	UnitResult RollUnits(std::uint32_t count, std::uint32_t known, std::uint32_t& budget,
		float chance, Random&& random, Write&& write)
	{
		UnitResult result;
		for (auto i = known; i < count && budget; ++i) {
			--budget;
			++result.attempted;
			if (random() < chance) {
				if (!write(i == 0)) {
					result.writeFailed = true;
					break;
				}
				++result.won;
			}
		}
		return result;
	}
}
