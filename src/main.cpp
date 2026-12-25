#include <F4SE/F4SE.h>
#include <RE/Fallout.h>
#include <RE/M/MenuOpenCloseEvent.h>
#include <RE/U/UI.h>
#include <MinHook.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <unordered_set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "Core.h"

namespace
{
	constexpr std::uint32_t kPlayerID = 0x14;
	constexpr std::uint32_t kFactionVendorFlag = 1u << 14;  // FACT DATA vendor flag
	constexpr std::uint32_t kSerializationID = 0x4C484154;  // LHAT
	constexpr std::uint32_t kNPCRecord = 0x4E504353;        // NPCS
	constexpr std::uint32_t kNPCRecordVersion = 2;
	constexpr std::uint32_t kWorldRecord = 0x57524C44;      // WRLD
	constexpr std::uint32_t kVendorRecord = 0x56454E44;     // VEND
	constexpr std::size_t   kSavedEffectIDLength = 128;

	const std::filesystem::path kRoot{ "Data/F4SE/Plugins/fo4-unusuals" };
	const std::filesystem::path kEffectDefinitions{ kRoot / "effects" };
	const std::filesystem::path kDropFolder{ "Data/Meshes/fo4-unusuals/Effects" };

	struct Loaded
	{
		Core::Effect      effect;
		RE::BGSArtObject* art{ nullptr };
	};

	struct WornHat
	{
		RE::TESObjectARMO*       armor{ nullptr };
		RE::BGSInventoryItem*    item{ nullptr };
		RE::BGSInventoryItem::Stack* stack{ nullptr };
	};

	struct SavedNPCRoll
	{
		std::uint32_t actorID{ 0 };
		std::uint32_t baseID{ 0 };
		char       effectID[kSavedEffectIDLength]{};
	};

	std::vector<Core::Effect>          g_effects;
	std::vector<Loaded>                g_loaded;
	std::map<std::uint32_t, std::string>  g_npcRolls;
	std::map<std::uint32_t, std::uint32_t> g_npcBases;  // detects reused FFxxxxxx actor IDs
	std::unordered_set<std::uint32_t>     g_worldRolls;
	// (container, armor) -> unnamed hats already rolled or sold by the player
	std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> g_vendorSeen;
	std::int32_t g_bonusMin = 2500;
	std::int32_t g_bonusMax = 5000;
	float        g_hatValueForMax = 200.0F;
	std::unordered_set<std::uint32_t>     g_vendorContainerIDs;
	float                              g_chance = 0.1F;
	float                              g_vendorChance = 0.1F;
	float                              g_maxRating = 0.0F;
	std::mt19937                       g_random{ std::random_device{}() };

	float Roll() { return std::uniform_real_distribution<float>{ 0.0F, 1.0F }(g_random); }

	Core::Values ReadFile(const std::filesystem::path& a_path)
	{
		std::ifstream file(a_path);
		return Core::Parse(file);
	}

	std::string MakePrefix(std::string_view a_stem)
	{
		std::string result;
		result.reserve(a_stem.size() + 8);
		for (std::size_t i = 0; i < a_stem.size(); ++i) {
			const auto ch = static_cast<unsigned char>(a_stem[i]);
			if (ch == '_' || ch == '-' || ch == '.') {
				if (!result.empty() && result.back() != ' ') {
					result.push_back(' ');
				}
				continue;
			}
			if (std::isupper(ch) && i > 0 && !result.empty() && result.back() != ' ' &&
				std::islower(static_cast<unsigned char>(a_stem[i - 1]))) {
				result.push_back(' ');
			}
			result.push_back(static_cast<char>(ch));
		}
		while (!result.empty() && result.back() == ' ') {
			result.pop_back();
		}
		if (!result.empty()) {
			result[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(result[0])));
		}
		return result;
	}

	std::string LowerExtension(const std::filesystem::path& a_path)
	{
		auto ext = a_path.extension().string();
		std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return ext;
	}

	// An effect can be supplied either as a definition INI (the bundled vanilla
	// particle pack) or as a loose NIF dropped into Data/Meshes/fo4-unusuals/Effects.
	// Loose NIFs need no companion INI: their filename becomes their effect name.
	void LoadConfig()
	{
		g_effects.clear();
		g_loaded.clear();

		const auto settings = ReadFile(kRoot / "settings.ini");
		g_chance = std::clamp(Core::Number(settings, "chance", g_chance), 0.0F, 1.0F);
		const auto configuredVendorChance = Core::Number(settings, "vendor_stock_chance", -1.0F);
		g_vendorChance = configuredVendorChance < 0.0F ? g_chance : std::clamp(configuredVendorChance, 0.0F, 1.0F);
		g_maxRating = Core::Number(settings, "max_armor_rating", g_maxRating);

		g_bonusMin = std::max(0, static_cast<std::int32_t>(Core::Number(settings, "bonus_min", 2500.0F)));
		g_bonusMax = std::max(g_bonusMin, static_cast<std::int32_t>(Core::Number(settings, "bonus_max", 5000.0F)));
		g_hatValueForMax = Core::Number(settings, "hat_value_for_max", 200.0F);

		std::error_code ec;
		std::filesystem::create_directories(kEffectDefinitions, ec);
		ec.clear();
		if (std::filesystem::exists(kEffectDefinitions, ec) && !ec) {
			for (const auto& entry : std::filesystem::directory_iterator(kEffectDefinitions, ec)) {
				if (ec) {
					break;
				}
				if (LowerExtension(entry.path()) != ".ini") {
					continue;
				}
				auto values = ReadFile(entry.path());
				if (Core::Number(values, "enabled", 1.0F) == 0.0F || values["prefix"].empty()) {
					continue;
				}
				g_effects.push_back({ entry.path().stem().string(), values["prefix"], values["mesh"],
					values["node"].empty() ? "HEAD" : values["node"], Core::Number(values, "weight", 1.0F), Core::Number(values, "value_tier", 0.5F) });
			}
		}

		ec.clear();
		std::filesystem::create_directories(kDropFolder, ec);
		ec.clear();
		if (std::filesystem::exists(kDropFolder, ec) && !ec) {
			for (const auto& entry : std::filesystem::directory_iterator(kDropFolder, ec)) {
				if (ec) {
					break;
				}
				if (LowerExtension(entry.path()) != ".nif" || !entry.is_regular_file(ec)) {
					continue;
				}
				const auto stem = entry.path().stem().string();
				if (stem.empty()) {
					continue;
				}
				const auto id = "drop_" + stem;
				const auto duplicate = std::any_of(g_effects.begin(), g_effects.end(), [&](const Core::Effect& a_effect) {
					return a_effect.id == id;
				});
				if (duplicate) {
					continue;
				}
				const auto mesh = std::string{ "fo4-unusuals\\Effects\\" } + entry.path().filename().string();
				g_effects.push_back({ id, MakePrefix(stem), mesh, "HEAD", 1.0F });
			}
		}

		std::sort(g_effects.begin(), g_effects.end(), [](const auto& a, const auto& b) { return a.id < b.id; });
		REX::INFO("loaded {} effects ({} INI definitions plus dropped NIFs)", g_effects.size(),
			std::count_if(g_effects.begin(), g_effects.end(), [](const Core::Effect& a_effect) { return !a_effect.id.starts_with("drop_"); }));
	}

	// Vendor factions point at their actual merchant stock reference through VENC.
	// Cache only those references; ordinary containers (including player-owned
	// storage) are never treated as stock.
	void LoadVendorContainers()
	{
		g_vendorContainerIDs.clear();
		const auto dataHandler = RE::TESDataHandler::GetSingleton();
		if (!dataHandler) {
			return;
		}
		for (const auto faction : dataHandler->GetFormArray<RE::TESFaction>()) {
			if (faction && (faction->data.flags & kFactionVendorFlag) != 0 && faction->vendorData.merchantContainer) {
				g_vendorContainerIDs.insert(faction->vendorData.merchantContainer->GetFormID());
			}
		}
		REX::INFO("found {} vendor merchant containers", g_vendorContainerIDs.size());
	}

	// Art objects let Fallout 4 run the particle controllers in the NIF itself.
	void CreateArtObjects()
	{
		const auto factory = RE::ConcreteFormFactory<RE::BGSArtObject>::GetFormFactory();
		for (const auto& effect : g_effects) {
			RE::BGSArtObject* art = nullptr;
			if (!effect.mesh.empty() && factory) {
				art = factory->Create();
				if (art) {
					art->SetModel(effect.mesh.c_str());
					art->data.artType = RE::BGSArtObject::ArtType::kMagicEnchantEffect;
				}
			}
			g_loaded.push_back({ effect, art });
		}
	}

	bool IsVanityHat(const RE::TESObjectARMO& a_armor)
	{
		return (a_armor.FillsBipedSlot(RE::BIPED_OBJECT::kHairTop) || a_armor.FillsBipedSlot(RE::BIPED_OBJECT::kHairLong)) &&
		       !a_armor.FillsBipedSlot(RE::BIPED_OBJECT::kBody) &&
		       static_cast<float>(a_armor.armorData.rating) <= g_maxRating;
	}

	// CommonLibF4 exposes Fallout 4 item names through TESFullName rather than
	// the Skyrim-style TESBoundObject::GetName() helper.
	const char* ArmorName(const RE::TESObjectARMO* a_armor)
	{
		const auto name = a_armor->GetFullName();
		return name ? name : "";
	}

	std::string SavedName(const RE::ExtraDataList* a_extra)
	{
		if (a_extra) {
			if (const auto text = a_extra->GetByType<RE::ExtraTextDisplayData>()) {
				return text->displayName.c_str();
			}
		}
		return {};
	}

	const Loaded* FindLoaded(const std::string& a_name)
	{
		const auto effect = Core::Match(g_effects, a_name);
		if (!effect) {
			return nullptr;
		}
		for (const auto& loaded : g_loaded) {
			if (loaded.effect.id == effect->id) {
				return &loaded;
			}
		}
		return nullptr;
	}

	const Loaded* FindLoadedByID(std::string_view a_id)
	{
		if (a_id.empty()) {
			return nullptr;
		}
		for (const auto& loaded : g_loaded) {
			if (loaded.effect.id == a_id) {
				return &loaded;
			}
		}
		return nullptr;
	}


	// Call while the actor's inventoryList write lock is held. Fallout 4 stores
	// equipped NPC outfit instances in BGSInventoryItem stacks, just like the
	// player's inventoryList; the stack equip flags identify the worn instance.
	WornHat FindWornHat(RE::Actor* a_actor)
	{
		WornHat result;
		if (!a_actor || !a_actor->inventoryList) {
			return result;
		}
		for (auto& item : a_actor->inventoryList->data) {
			const auto armor = item.object ? item.object->As<RE::TESObjectARMO>() : nullptr;
			if (!armor || !IsVanityHat(*armor)) {
				continue;
			}
			for (auto stack = item.stackData.get(); stack; stack = stack->nextStack.get()) {
				if (stack->IsEquipped()) {
					return { armor, &item, stack };
				}
			}
		}
		return result;
	}

	// Stops our effects on a_ref, leaving one instance of a_keep running.
	// Returns true if a_keep was already running.
	bool StopEffects(RE::TESObjectREFR* a_ref, const RE::BGSArtObject* a_keep = nullptr)
	{
		bool kept = false;
		const auto lists = RE::ProcessLists::GetSingleton();
		if (!lists) {
			return kept;
		}
		lists->ForEachModelEffect([&](RE::ModelReferenceEffect* a_effect) {
			const bool ours = std::any_of(g_loaded.begin(), g_loaded.end(),
				[a_effect](const Loaded& a_loaded) { return a_loaded.art && a_loaded.art == a_effect->artObject; });
			if (ours && !a_effect->finished && a_effect->target.get().get() == a_ref) {
				if (!kept && a_keep && a_effect->artObject == a_keep) {
					kept = true;
				} else {
					a_effect->finished = true;
				}
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
		return kept;
	}

	void Apply(RE::TESObjectREFR* a_ref, const Loaded& a_loaded, bool a_worn)
	{
		const auto root = a_ref->Get3D();
		if (!root || !a_loaded.art || StopEffects(a_ref, a_loaded.art)) {
			return;
		}
		RE::NiAVObject* node = nullptr;
		if (a_worn) {
			const auto& wanted = a_loaded.effect.node;
			node = root->GetObjectByName(RE::BSFixedString(wanted.empty() ? "HEAD" : wanted.c_str()));
		}
		a_ref->ApplyArtObject(a_loaded.art, -1.0F, nullptr, false, false, node);
	}

	// Each NPC receives one persistent roll the first time they wear an unnamed
	// vanity hat. Changing hats or reloading cells never rerolls them.
	void ProcessNPC(std::uint32_t a_actorID)
	{
		if (a_actorID == kPlayerID) {
			return;
		}
		const auto actor = RE::TESForm::GetFormByID<RE::Actor>(a_actorID);
		if (!actor) {
			return;
		}
		if (!actor->inventoryList) {
			StopEffects(actor);
			return;
		}

		WornHat wornHat;
		std::string savedName;
		bool hasHat = false;
		{
			const RE::BSAutoWriteLock lock{ actor->inventoryList->rwLock };
			wornHat = FindWornHat(actor);
			if (wornHat.armor && wornHat.item && wornHat.stack) {
				hasHat = true;
				const auto base = actor->GetObjectReference();
				const auto baseID = base ? base->GetFormID() : 0;
				if (Core::IsGeneratedReferenceID(a_actorID) && g_npcBases[a_actorID] != 0 && g_npcBases[a_actorID] != baseID) {
					g_npcRolls.erase(a_actorID);  // the ID now belongs to someone else
				}
				g_npcBases[a_actorID] = baseID;
				// One roll per NPC, spent only on an unnamed hat they are
				// wearing. Later hats are never renamed by this NPC.
				const bool named = wornHat.stack->extra && wornHat.stack->extra->HasType<RE::ExtraTextDisplayData>();
				if (!named && !g_effects.empty() && !g_npcRolls.contains(a_actorID)) {
					const Core::Effect* effect = Roll() < g_chance ? Core::Pick(g_effects, Roll()) : nullptr;
					g_npcRolls.emplace(a_actorID, effect ? effect->id : std::string{});
					REX::INFO("NPC {:08X} received its one-time hat roll: {}", a_actorID, effect ? effect->id : "no effect");

					const char* current = wornHat.item->GetDisplayFullName(wornHat.stack->extra.get());
					const std::string name = current && *current ? current : ArmorName(wornHat.armor);
					if (effect && !name.empty()) {
						if (!wornHat.stack->extra) {
							wornHat.stack->extra = RE::BSTSmartPointer<RE::ExtraDataList>(new RE::ExtraDataList());
						}
						wornHat.stack->extra->SetOverrideName(Core::ApplyPrefix(name, effect).c_str());
					}
				}

				// The visual follows the hat's name, whoever wears it.
				savedName = SavedName(wornHat.stack->extra.get());
			}
		}

		if (!hasHat) {
			StopEffects(actor);
			return;
		}
		if (const auto loaded = FindLoaded(savedName)) {
			Apply(actor, *loaded, true);
		} else {
			StopEffects(actor);
		}
	}

	// The player never rolls or renames anything; this only shows the effect of
	// an already-named hat they are wearing.
	void ProcessPlayer()
	{
		const auto player = RE::PlayerCharacter::GetSingleton();
		if (!player || !player->inventoryList) {
			return;
		}
		std::string savedName;
		{
			const RE::BSAutoReadLock lock{ player->inventoryList->rwLock };
			const auto wornHat = FindWornHat(player);
			if (wornHat.stack) {
				savedName = SavedName(wornHat.stack->extra.get());
			}
		}
		if (const auto loaded = FindLoaded(savedName)) {
			Apply(player, *loaded, true);
		} else {
			StopEffects(player);
		}
	}

	void QueuePlayer()
	{
		F4SE::GetTaskInterface()->AddTask([] { ProcessPlayer(); });
	}

	void ProcessWorldItem(std::uint32_t a_formID)
	{
		const auto ref = RE::TESForm::GetFormByID<RE::TESObjectREFR>(a_formID);
		if (!ref || !ref->GetObjectReference()) {
			return;
		}
		const auto armor = ref->GetObjectReference()->As<RE::TESObjectARMO>();
		if (!armor || !IsVanityHat(*armor)) {
			return;
		}

		const auto savedName = SavedName(ref->extraList.get());
		if (!savedName.empty()) {
			// Existing name data is the per-reference processed marker. It may
			// already contain our effect prefix, or belong to another mod.
			if (const auto loaded = FindLoaded(savedName)) {
				StopEffects(ref);
				Apply(ref, *loaded, false);
			}
			return;
		}
		// Dropped hats (FFxxxxxx) show an existing effect above but never roll.
		if (Core::IsGeneratedReferenceID(a_formID) || g_effects.empty() || g_worldRolls.contains(a_formID)) {
			return;
		}

		const char* rawName = ArmorName(armor);
		std::string name = rawName ? rawName : "";
		if (name.empty()) {
			return;
		}

		const Loaded* chosen = nullptr;
		if (Roll() < g_chance) {
			if (const auto effect = Core::Pick(g_effects, Roll())) {
				chosen = FindLoadedByID(effect->id);
				name = Core::ApplyPrefix(name, effect);
			}
		}
		g_worldRolls.insert(a_formID);  // failed rolls are remembered without renaming
		if (chosen) {
			if (!ref->extraList) {
				ref->extraList = RE::BSTSmartPointer<RE::ExtraDataList>(new RE::ExtraDataList());
			}
			ref->extraList->SetOverrideName(name.c_str());
			REX::INFO("placed world hat {:08X} rolled {}", a_formID, chosen->effect.id);
			StopEffects(ref);
			Apply(ref, *chosen, false);
		}
	}

	// Roll every previously-unmarked vanity-hat stack in a real merchant stock
	// reference. ExtraTextDisplayData is saved with the item stack, so both a
	// successful roll and a failed roll survive save/load and barter transfers.
	void ProcessVendorStock(std::uint32_t a_containerID)
	{
		if (!g_vendorContainerIDs.contains(a_containerID)) {
			return;
		}
		const auto container = RE::TESForm::GetFormByID<RE::TESObjectREFR>(a_containerID);
		if (!container || !container->inventoryList || g_effects.empty()) {
			return;
		}

		std::uint32_t rolled = 0;
		const RE::BSAutoWriteLock lock{ container->inventoryList->rwLock };
		for (auto& item : container->inventoryList->data) {
			const auto armor = item.object ? item.object->As<RE::TESObjectARMO>() : nullptr;
			if (!armor || !IsVanityHat(*armor)) {
				continue;
			}
			auto& seen = g_vendorSeen[{ a_containerID, armor->GetFormID() }];
			std::uint32_t unnamed = 0;
			for (auto stack = item.stackData.get(); stack; stack = stack->nextStack.get()) {
				if (!stack->extra || !stack->extra->HasType<RE::ExtraTextDisplayData>()) {
					unnamed += stack->GetCount();
				}
			}
			std::uint32_t fresh = unnamed > seen ? unnamed - seen : 0;
			for (auto stack = item.stackData.get(); stack && fresh; stack = stack->nextStack.get()) {
				if (stack->extra && stack->extra->HasType<RE::ExtraTextDisplayData>()) {
					continue;
				}
				const auto count = stack->GetCount();
				fresh -= std::min(fresh, count);
				++rolled;
				if (Roll() >= g_vendorChance) {
					continue;
				}
				const auto effect = Core::Pick(g_effects, Roll());
				const char* current = item.GetDisplayFullName(stack->extra.get());
				std::string name = current && *current ? current : ArmorName(armor);
				if (!effect || name.empty()) {
					continue;
				}
				name = Core::ApplyPrefix(name, effect);
				if (!stack->extra) {
					stack->extra = RE::BSTSmartPointer<RE::ExtraDataList>(new RE::ExtraDataList());
				}
				stack->extra->SetOverrideName(name.c_str());
				unnamed -= std::min(unnamed, count);
				REX::INFO("vendor stock {:08X} rolled {}", a_containerID, effect->id);
			}
			seen = unnamed;
		}
		if (rolled) {
			REX::INFO("rolled {} new vanity-hat stock stacks in vendor container {:08X}", rolled, a_containerID);
		}
	}

	void QueueVendorStock(std::uint32_t a_containerID)
	{
		if (a_containerID != 0 && g_vendorContainerIDs.contains(a_containerID)) {
			F4SE::GetTaskInterface()->AddTask([a_containerID] { ProcessVendorStock(a_containerID); });
		}
	}

	void QueueAllVendorStock()
	{
		for (const auto containerID : g_vendorContainerIDs) {
			QueueVendorStock(containerID);
		}
	}

	void QueueNPC(std::uint32_t a_actorID)
	{
		if (a_actorID != 0 && a_actorID != kPlayerID) {
			F4SE::GetTaskInterface()->AddTask([a_actorID] { ProcessNPC(a_actorID); });
		}
	}

	// Process every actor currently represented in ProcessLists when a save is
	// loaded. Actors in unloaded cells are picked up later by ObjectLoaded.
	void QueueLoadedNPCs()
	{
		F4SE::GetTaskInterface()->AddTask([] {
			const auto processLists = RE::ProcessLists::GetSingleton();
			if (!processLists) {
				return;
			}
			for (const auto process : processLists->allProcesss) {
				if (!process) {
					continue;
				}
				for (const auto& handle : *process) {
					const auto actor = handle.get().get();
					if (actor && actor->GetFormID() != kPlayerID) {
						ProcessNPC(actor->GetFormID());
					}
				}
			}
		});
	}

	struct SavedVendor
	{
		std::uint32_t container, armor, count;
	};

	void SaveData(const F4SE::SerializationInterface* a_intfc)
	{
		if (!a_intfc) {
			return;
		}
		if (a_intfc->OpenRecord(kNPCRecord, kNPCRecordVersion)) {
			a_intfc->WriteRecordData(static_cast<std::uint32_t>(g_npcRolls.size()));
			for (const auto& [actorID, effectID] : g_npcRolls) {
				SavedNPCRoll saved{};
				saved.actorID = actorID;
				saved.baseID = g_npcBases[actorID];
				std::copy_n(effectID.data(), std::min(effectID.size(), kSavedEffectIDLength - 1), saved.effectID);
				a_intfc->WriteRecordData(saved);
			}
		}
		if (a_intfc->OpenRecord(kWorldRecord, 1)) {
			for (const auto id : g_worldRolls) {
				a_intfc->WriteRecordData(id);
			}
		}
		if (a_intfc->OpenRecord(kVendorRecord, 1)) {
			for (const auto& [key, count] : g_vendorSeen) {
				a_intfc->WriteRecordData(SavedVendor{ key.first, key.second, count });
			}
		}
	}

	void RevertData(const F4SE::SerializationInterface*)
	{
		g_npcRolls.clear();
		g_npcBases.clear();
		g_worldRolls.clear();
		g_vendorSeen.clear();
	}

	// Entries are kept even when the actor or reference is not in memory yet.
	void LoadData(const F4SE::SerializationInterface* a_intfc)
	{
		if (!a_intfc) {
			return;
		}
		RevertData(a_intfc);
		std::uint32_t type = 0;
		std::uint32_t version = 0;
		std::uint32_t length = 0;
		while (a_intfc->GetNextRecordInfo(type, version, length)) {
			if (type == kNPCRecord && (version == 1 || version == kNPCRecordVersion)) {
				std::uint32_t count = 0;
				if (a_intfc->ReadRecordData(count) != sizeof(count)) {
					continue;
				}
				for (std::uint32_t i = 0; i < count; ++i) {
					SavedNPCRoll saved{};
					if (a_intfc->ReadRecordData(saved.actorID) != sizeof(saved.actorID) ||
						(version >= 2 && a_intfc->ReadRecordData(saved.baseID) != sizeof(saved.baseID)) ||
						a_intfc->ReadRecordData(saved.effectID) != sizeof(saved.effectID)) {
						REX::WARN("truncated NPC roll record");
						break;
					}
					const auto actorID = a_intfc->ResolveFormID(saved.actorID);
					if (!actorID) {
						continue;  // its plugin was removed
					}
					saved.effectID[kSavedEffectIDLength - 1] = '\0';
					g_npcRolls[*actorID] = saved.effectID;
					if (saved.baseID) {
						g_npcBases[*actorID] = a_intfc->ResolveFormID(saved.baseID).value_or(0);
					}
				}
			} else if (type == kWorldRecord && version == 1) {
				for (std::uint32_t i = 0; i < length / sizeof(std::uint32_t); ++i) {
					std::uint32_t id = 0;
					if (a_intfc->ReadRecordData(id) != sizeof(id)) {
						break;
					}
					if (const auto resolved = a_intfc->ResolveFormID(id)) {
						g_worldRolls.insert(*resolved);
					}
				}
			} else if (type == kVendorRecord && version == 1) {
				for (std::uint32_t i = 0; i < length / sizeof(SavedVendor); ++i) {
					SavedVendor saved{};
					if (a_intfc->ReadRecordData(saved) != sizeof(saved)) {
						break;
					}
					const auto container = a_intfc->ResolveFormID(saved.container);
					const auto armor = a_intfc->ResolveFormID(saved.armor);
					if (container && armor) {
						g_vendorSeen[{ *container, *armor }] = saved.count;
					}
				}
			}
		}
		REX::INFO("restored {} NPC, {} world and {} vendor roll records", g_npcRolls.size(), g_worldRolls.size(), g_vendorSeen.size());
	}

	// ---- Item value ------------------------------------------------------
	// The bonus is computed from the saved item name, so it follows the hat
	// through trades and save/load and never changes the shared base form.
	thread_local int t_valueDepth = 0;  // one game function may call the other

	std::int32_t AddBonus(std::int32_t a_value, RE::TESBoundObject* a_object, const RE::ExtraDataList* a_extra)
	{
		const auto armor = a_object ? a_object->As<RE::TESObjectARMO>() : nullptr;
		if (!armor || !a_extra || !IsVanityHat(*armor)) {
			return a_value;
		}
		const auto effect = Core::Match(g_effects, SavedName(a_extra));
		return effect ? a_value + Core::ValueBonus(a_value, effect->valueTier, g_bonusMin, g_bonusMax, g_hatValueForMax) : a_value;
	}

	using StackValue_t = std::int32_t (*)(const RE::BGSInventoryItem*, std::uint32_t, bool);
	using ObjectValue_t = std::int32_t (*)(RE::TESBoundObject*, RE::ExtraDataList&);
	StackValue_t  g_stackValue = nullptr;
	ObjectValue_t g_objectValue = nullptr;

	std::int32_t StackValueHook(const RE::BGSInventoryItem* a_item, std::uint32_t a_stackID, bool a_scale)
	{
		++t_valueDepth;
		auto value = g_stackValue(a_item, a_stackID, a_scale);
		if (--t_valueDepth == 0 && a_item) {
			if (const auto stack = a_item->GetStackByID(a_stackID)) {
				value = AddBonus(value, a_item->object, stack->extra.get());
			}
		}
		return value;
	}

	std::int32_t ObjectValueHook(RE::TESBoundObject* a_object, RE::ExtraDataList& a_extra)
	{
		++t_valueDepth;
		auto value = g_objectValue(a_object, a_extra);
		if (--t_valueDepth == 0) {
			value = AddBonus(value, a_object, std::addressof(a_extra));
		}
		return value;
	}

	template <class T>
	void Hook(std::uintptr_t a_address, T a_detour, T& a_original, const char* a_label)
	{
		const auto target = reinterpret_cast<void*>(a_address);
		if (MH_CreateHook(target, reinterpret_cast<void*>(a_detour), reinterpret_cast<void**>(&a_original)) != MH_OK ||
			MH_EnableHook(target) != MH_OK) {
			REX::WARN("could not hook {}; some screens will show the base value", a_label);
		}
	}

	void InstallValueHooks()
	{
		if (MH_Initialize() != MH_OK) {
			REX::WARN("MinHook failed to start; item values are unchanged");
			return;
		}
		Hook(REL::Relocation<std::uintptr_t>{ RE::ID::BGSInventoryItem::GetInventoryValue }.address(), &StackValueHook, g_stackValue, "stack value");
		Hook(REL::Relocation<std::uintptr_t>{ RE::ID::BGSInventoryItemUtils::GetInventoryValue }.address(), &ObjectValueHook, g_objectValue, "object value");
	}

	class Events :
		public RE::BSTEventSink<RE::TESContainerChangedEvent>,
		public RE::BSTEventSink<RE::TESEquipEvent>,
		public RE::BSTEventSink<RE::TESObjectLoadedEvent>,
		public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
		RE::BSEventNotifyControl ProcessEvent(const RE::TESContainerChangedEvent& a_event, RE::BSTEventSource<RE::TESContainerChangedEvent>*) override
		{
			// Actor inventories are relevant only for NPC wear rolls. Vendor stock
			// is separately recognized by its VENC merchant-container reference.
			const auto queueActor = [](std::uint32_t a_formID) {
				if (a_formID != 0 && a_formID != kPlayerID && RE::TESForm::GetFormByID<RE::Actor>(a_formID)) {
					QueueNPC(a_formID);
				}
			};
			if (a_event.newContainerFormID == kPlayerID || a_event.oldContainerFormID == kPlayerID) {
				QueuePlayer();
			}
			queueActor(a_event.newContainerFormID);
			queueActor(a_event.oldContainerFormID);
			// Hats the player sells count as already rolled, so they cannot be farmed.
			// Queued before the scan below so the credit is applied first.
			if (a_event.oldContainerFormID == kPlayerID && a_event.itemCount > 0 &&
				g_vendorContainerIDs.contains(a_event.newContainerFormID)) {
				const auto key = std::pair{ a_event.newContainerFormID, a_event.baseObjectFormID };
				const auto count = static_cast<std::uint32_t>(a_event.itemCount);
				F4SE::GetTaskInterface()->AddTask([key, count] { g_vendorSeen[key] += count; });
			}
			QueueVendorStock(a_event.newContainerFormID);
			QueueVendorStock(a_event.oldContainerFormID);
			return RE::BSEventNotifyControl::kContinue;
		}

		RE::BSEventNotifyControl ProcessEvent(const RE::TESEquipEvent& a_event, RE::BSTEventSource<RE::TESEquipEvent>*) override
		{
			if (a_event.actor) {
				if (a_event.actor->GetFormID() == kPlayerID) {
					QueuePlayer();
				} else {
					QueueNPC(a_event.actor->GetFormID());
				}
			}
			return RE::BSEventNotifyControl::kContinue;
		}

		RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent& a_event, RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override
		{
			if (a_event.loaded) {
				const auto id = a_event.formID;
				if (id == kPlayerID) {
					QueuePlayer();
				} else if (RE::TESForm::GetFormByID<RE::Actor>(id)) {
					QueueNPC(id);
				} else {
					if (!Core::IsGeneratedReferenceID(id)) {
						QueueVendorStock(id);
					}
					F4SE::GetTaskInterface()->AddTask([id] { ProcessWorldItem(id); });
				}
			}
			return RE::BSEventNotifyControl::kContinue;
		}

		RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent& a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
		{
			// Vendor stock can be materialized in its remote merchant reference
			// on barter-menu open; scan only faction-linked VENC containers.
			if (a_event.opening && a_event.menuName == "BarterMenu") {
				QueueAllVendorStock();
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	} g_events;

	void OnMessage(F4SE::MessagingInterface::Message* a_message)
	{
		static bool ready = false;
		if (a_message->type == F4SE::MessagingInterface::kGameDataReady && !ready) {
			ready = true;
			LoadConfig();
			LoadVendorContainers();
			CreateArtObjects();
			InstallValueHooks();
			RE::TESContainerChangedEvent::GetEventSource()->RegisterSink(&g_events);
			RE::TESEquipEvent::GetEventSource()->RegisterSink(&g_events);
			RE::TESObjectLoadedEvent::GetEventSource()->RegisterSink(&g_events);
			if (const auto ui = RE::UI::GetSingleton()) {
				ui->RegisterSink<RE::MenuOpenCloseEvent>(&g_events);
			}
		} else if (a_message->type == F4SE::MessagingInterface::kPostLoadGame ||
			       a_message->type == F4SE::MessagingInterface::kNewGame) {
			QueuePlayer();
			QueueLoadedNPCs();
			QueueAllVendorStock();
		}
	}
}

F4SE_PLUGIN_LOAD(const F4SE::LoadInterface* a_f4se)
{
	F4SE::Init(a_f4se);
	if (const auto* serialization = F4SE::GetSerializationInterface()) {
		serialization->SetUniqueID(kSerializationID);
		serialization->SetSaveCallback(SaveData);
		serialization->SetLoadCallback(LoadData);
		serialization->SetRevertCallback(RevertData);
	} else {
		REX::WARN("serialization interface unavailable; NPC rolls will not persist between saves");
	}
	return F4SE::GetMessagingInterface()->RegisterListener(OnMessage);
}
