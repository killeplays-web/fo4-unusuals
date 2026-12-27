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
#include <chrono>
#include <mutex>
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
#include "WorkQueue.h"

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
	// Only the pump and serialization callbacks touch roll state. Keep this
	// mutex separate from the event queue and never call engine APIs under it.
	struct RollState
	{
		std::map<std::uint32_t, std::string> npcRolls;
		std::map<std::uint32_t, std::uint32_t> npcBases;
		std::unordered_set<std::uint32_t> worldRolls;
		std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> vendorSeen;
	};

	Core::WorkQueue g_work;
	std::mutex g_stateMutex;
	RollState g_state;
	using Request = Core::WorkQueue::Request;
	constexpr std::size_t kMaxWorkPerPump = 24;
	constexpr auto kPumpBudget = std::chrono::milliseconds(2);
	constexpr auto kPumpInterval = std::chrono::milliseconds(16);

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


	// Call only while the inventory's read or write lock is held. Fallout 4 stores
	// equipped NPC outfit instances in BGSInventoryItem stacks, just like the
	// player's inventoryList; the stack equip flags identify the worn instance.
	WornHat FindWornHat(RE::BGSInventoryList& a_inventory)
	{
		WornHat result;
		for (auto& item : a_inventory.data) {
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

	enum class EffectScan
	{
		kBusy,
		kNone,
		kKept
	};

	// CommonLib's ForEachModelEffect takes a blocking spin lock. Try the
	// same native lock explicitly instead, and compare handles rather than
	// resolving target pointers while holding the effects-list lock.
	EffectScan StopEffects(RE::TESObjectREFR* a_ref, const RE::BGSArtObject* a_keep = nullptr)
	{
		const auto lists = RE::ProcessLists::GetSingleton();
		if (!lists) {
			return EffectScan::kBusy;
		}
		const auto target = a_ref->GetHandle();
		if (!target) {
			return EffectScan::kNone;
		}
		std::unique_lock effectsLock{ lists->magicEffectsLock, std::try_to_lock };
		if (!effectsLock) {
			return EffectScan::kBusy;
		}
		bool kept = false;
		for (const auto& temp : lists->magicEffects) {
			const auto effect = temp ? temp->As<RE::ModelReferenceEffect>() : nullptr;
			if (!effect || effect->finished || effect->target != target) {
				continue;
			}
			const bool ours = std::any_of(g_loaded.begin(), g_loaded.end(),
				[effect](const Loaded& loaded) { return loaded.art && loaded.art == effect->artObject; });
			if (ours) {
				if (!kept && a_keep && effect->artObject == a_keep) {
					kept = true;
				} else {
					effect->finished = true;
				}
			}
		}
		return kept ? EffectScan::kKept : EffectScan::kNone;
	}

	bool ClearEffects(RE::TESObjectREFR* ref)
	{
		return StopEffects(ref) != EffectScan::kBusy;
	}

	bool Apply(RE::TESObjectREFR* a_ref, const Loaded& a_loaded, bool a_worn)
	{
		const auto root = a_ref->Get3D();
		if (!root || !a_loaded.art) {
			return true;
		}
		const auto scan = StopEffects(a_ref, a_loaded.art);
		if (scan == EffectScan::kBusy) {
			return false;
		}
		if (scan == EffectScan::kKept) {
			return true;
		}
		RE::NiAVObject* node = nullptr;
		if (a_worn) {
			const auto& wanted = a_loaded.effect.node;
			node = root->GetObjectByName(RE::BSFixedString(wanted.empty() ? "HEAD" : wanted.c_str()));
		}
		a_ref->ApplyArtObject(a_loaded.art, -1.0F, nullptr, false, false, node);
		return true;
	}

	// Each NPC receives one persistent roll the first time they wear an unnamed
	// vanity hat. Changing hats or reloading cells never rerolls them.
	// If the inventory is busy, defer before spending a roll or touching
	// effects. A busy effects list also defers; saved names prevent rerolls.
	bool ProcessNPC(RE::Actor* actor, const Request& request)
	{
		const auto a_actorID = request.id;
		const auto inventory = actor->inventoryList;
		if (!inventory) {
			return ClearEffects(actor);
		}

		std::string savedName;
		bool hasHat = false;
		{
			Core::TryInventoryLock<RE::BSReadWriteLock, true> lock{ inventory->rwLock };
			if (!lock || actor->inventoryList != inventory) {
				return false;
			}
			if (!g_work.IsCurrent(request.generation)) {
				return true;
			}
			const auto wornHat = FindWornHat(*inventory);
			if (wornHat.armor && wornHat.item && wornHat.stack) {
				hasHat = true;
				const auto base = actor->GetObjectReference();
				const auto baseID = base ? base->GetFormID() : 0;
				const bool named = wornHat.stack->extra && wornHat.stack->extra->HasType<RE::ExtraTextDisplayData>();
				const Core::Effect* effect = nullptr;
				bool rolled = false;
				{
					std::lock_guard stateLock{ g_stateMutex };
					if (!g_work.IsCurrent(request.generation)) {
						return true;
					}
					auto& previousBase = g_state.npcBases[a_actorID];
					if (Core::IsGeneratedReferenceID(a_actorID) && previousBase != 0 && previousBase != baseID) {
						g_state.npcRolls.erase(a_actorID);
					}
					previousBase = baseID;
					// One roll per NPC, spent only on an unnamed worn hat.
					if (!named && !g_effects.empty() && !g_state.npcRolls.contains(a_actorID)) {
						effect = Roll() < g_chance ? Core::Pick(g_effects, Roll()) : nullptr;
						g_state.npcRolls.emplace(a_actorID, effect ? effect->id : std::string{});
						rolled = true;
					}
				}
				if (rolled) {
					REX::INFO("NPC {:08X} received its one-time hat roll: {}", a_actorID, effect ? effect->id : "no effect");
					if (effect) {
						const char* current = wornHat.item->GetDisplayFullName(wornHat.stack->extra.get());
						const std::string name = current && *current ? current : ArmorName(wornHat.armor);
						if (!name.empty()) {
							if (!wornHat.stack->extra) {
								wornHat.stack->extra = RE::BSTSmartPointer<RE::ExtraDataList>(new RE::ExtraDataList());
							}
							wornHat.stack->extra->SetOverrideName(Core::ApplyPrefix(name, effect).c_str());
						}
					}
				}
				savedName = SavedName(wornHat.stack->extra.get());
			}
		}
		// Visual operations can touch the scene graph. Never do them while an
		// inventory lock (or the private queue/state lock) is held.
		if (g_work.IsCurrent(request.generation)) {
			if (const auto loaded = hasHat ? FindLoaded(savedName) : nullptr) {
				return Apply(actor, *loaded, true);
			} else {
				return ClearEffects(actor);
			}
		}
		return true;
	}

	// The player never rolls or renames anything.
	bool ProcessPlayer(RE::Actor* player, const Request& request)
	{
		const auto inventory = player->inventoryList;
		if (!inventory) {
			return true;
		}
		std::string savedName;
		{
			Core::TryInventoryLock<RE::BSReadWriteLock, false> lock{ inventory->rwLock };
			if (!lock || player->inventoryList != inventory) {
				return false;
			}
			if (!g_work.IsCurrent(request.generation)) {
				return true;
			}
			const auto wornHat = FindWornHat(*inventory);
			if (wornHat.stack) {
				savedName = SavedName(wornHat.stack->extra.get());
			}
		}
		if (g_work.IsCurrent(request.generation)) {
			if (const auto loaded = FindLoaded(savedName)) {
				return Apply(player, *loaded, true);
			} else {
				return ClearEffects(player);
			}
		}
		return true;
	}

	bool ProcessWorldItem(RE::TESObjectREFR* ref, const Request& request)
	{
		const auto a_formID = request.id;
		if (!ref || !ref->GetObjectReference()) {
			return true;
		}
		const auto armor = ref->GetObjectReference()->As<RE::TESObjectARMO>();
		if (!armor || !IsVanityHat(*armor)) {
			return true;
		}

		const auto savedName = SavedName(ref->extraList.get());
		if (!savedName.empty()) {
			// Existing name data is the per-reference processed marker. It may
			// already contain our effect prefix, or belong to another mod.
			if (const auto loaded = FindLoaded(savedName)) {
				return Apply(ref, *loaded, false);
			}
			return true;
		}
		// Dropped hats (FFxxxxxx) show an existing effect above but never roll.
		if (Core::IsGeneratedReferenceID(a_formID) || g_effects.empty()) {
			return true;
		}
		{
			std::lock_guard stateLock{ g_stateMutex };
			if (!g_work.IsCurrent(request.generation) || g_state.worldRolls.contains(a_formID)) {
				return true;
			}
		}

		const char* rawName = ArmorName(armor);
		std::string name = rawName ? rawName : "";
		if (name.empty()) {
			return true;
		}

		const Loaded* chosen = nullptr;
		if (Roll() < g_chance) {
			if (const auto effect = Core::Pick(g_effects, Roll())) {
				chosen = FindLoadedByID(effect->id);
				name = Core::ApplyPrefix(name, effect);
			}
		}
		{
			std::lock_guard stateLock{ g_stateMutex };
			if (!g_work.IsCurrent(request.generation)) {
				return true;
			}
			g_state.worldRolls.insert(a_formID);  // failed rolls are remembered without renaming
		}
		if (chosen) {
			if (!ref->extraList) {
				ref->extraList = RE::BSTSmartPointer<RE::ExtraDataList>(new RE::ExtraDataList());
			}
			ref->extraList->SetOverrideName(name.c_str());
			REX::INFO("placed world hat {:08X} rolled {}", a_formID, chosen->effect.id);
			return Apply(ref, *chosen, false);
		}
		return true;
	}

	// Roll every previously-unmarked vanity-hat stack in a real merchant stock
	// reference. ExtraTextDisplayData is saved with the item stack, so both a
	// successful roll and a failed roll survive save/load and barter transfers.
	// Credit sales exactly once, only after the inventory try-lock succeeds.
	// If the reference is not materialized, keep the credit for a later scan.
	void ApplySaleCredits(const Request& request)
	{
		std::lock_guard stateLock{ g_stateMutex };
		if (!g_work.IsCurrent(request.generation)) {
			return;
		}
		for (const auto& [armor, count] : request.sales) {
			auto& seen = g_state.vendorSeen[{ request.id, armor }];
			seen = Core::WorkQueue::AddCount(seen, count);
		}
	}

	bool ProcessVendorStock(RE::TESObjectREFR* container, const Request& request)
	{
		const auto a_containerID = request.id;
		const auto inventory = container ? container->inventoryList : nullptr;
		if (!inventory || g_effects.empty()) {
			ApplySaleCredits(request);
			return true;
		}

		std::uint32_t rolled = 0;
		Core::TryInventoryLock<RE::BSReadWriteLock, true> lock{ inventory->rwLock };
		if (!lock || container->inventoryList != inventory) {
			return false;
		}
		if (!g_work.IsCurrent(request.generation)) {
			return true;
		}
		ApplySaleCredits(request);
		for (auto& item : inventory->data) {
			const auto armor = item.object ? item.object->As<RE::TESObjectARMO>() : nullptr;
			if (!armor || !IsVanityHat(*armor)) {
				continue;
			}
			const auto key = std::pair{ a_containerID, armor->GetFormID() };
			std::uint32_t seen = 0;
			{
				std::lock_guard stateLock{ g_stateMutex };
				if (!g_work.IsCurrent(request.generation)) {
					return true;
				}
				seen = g_state.vendorSeen[key];
			}
			std::uint32_t unnamed = 0;
			for (auto stack = item.stackData.get(); stack; stack = stack->nextStack.get()) {
				if (!stack->extra || !stack->extra->HasType<RE::ExtraTextDisplayData>()) {
					unnamed = Core::WorkQueue::AddCount(unnamed, stack->GetCount());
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
			{
				std::lock_guard stateLock{ g_stateMutex };
				if (!g_work.IsCurrent(request.generation)) {
					return true;
				}
				g_state.vendorSeen[key] = unnamed;
			}
		}
		if (rolled) {
			REX::INFO("rolled {} new vanity-hat stock stacks in vendor container {:08X}", rolled, a_containerID);
		}
		return true;
	}

	// Expand rescans to ordinary ID-only work. No bulk inventory mutation is
	// performed inside the rescan, and duplicate IDs merge in the queue.
	void ExpandScan(const Request& request)
	{
		if (request.flags & Core::WorkQueue::kScanActors) {
			if (const auto processLists = RE::ProcessLists::GetSingleton()) {
				for (const auto process : processLists->allProcesss) {
					if (!process) {
						continue;
					}
					for (const auto& handle : *process) {
						const auto actor = handle.get();
						if (actor) {
							g_work.EnqueueCurrent(request.generation, actor->GetFormID());
						}
					}
				}
			}
		}
		if (request.flags & Core::WorkQueue::kScanVendors) {
			for (const auto id : g_vendorContainerIDs) {
				g_work.EnqueueCurrent(request.generation, id);
			}
		}
	}

	bool ProcessRequest(const Request& request)
	{
		if (!request.id) {
			ExpandScan(request);
			return true;
		}
		// GetFormByID itself takes a blocking all-forms read lock. Try that
		// lock explicitly and pin the reference while it is still protected.
		RE::NiPointer<RE::TESObjectREFR> ref;
		{
			const auto [forms, formLock] = RE::TESForm::GetAllForms();
			Core::TryInventoryLock<RE::BSReadWriteLock, false> lock{ formLock.get() };
			if (!lock) {
				return false;
			}
			if (forms) {
				const auto it = forms->find(request.id);
				if (it != forms->end() && it->second) {
					ref = RE::NiPointer<RE::TESObjectREFR>{ it->second->As<RE::TESObjectREFR>() };
				}
			}
		}
		if (!g_work.IsCurrent(request.generation)) {
			return true;
		}
		if (g_vendorContainerIDs.contains(request.id)) {
			return ProcessVendorStock(ref.get(), request);
		}
		if (!ref) {
			return true;  // unloaded/deleted; a later load event may enqueue it again
		}
		if (const auto actor = ref->As<RE::Actor>()) {
			return request.id == kPlayerID ? ProcessPlayer(actor, request) : ProcessNPC(actor, request);
		}
		if (request.flags & Core::WorkQueue::kWorld) {
			return ProcessWorldItem(ref.get(), request);
		}
		return true;
	}

	// Registered once at plugin initialization. F4SE executes permanent tasks
	// under its task-queue lock, so event producers must NEVER call AddTask.
	// Take releases our own queue mutex before any game work begins.
	void PumpWork()
	{
		// F4SE's permanent callback may run several times in a single frame.
		// Throttle retries/work and retain one consumer even if that changes.
		static std::mutex pumpMutex;
		static std::chrono::steady_clock::time_point nextPump{};
		std::unique_lock pumpLock{ pumpMutex, std::try_to_lock };
		const auto now = std::chrono::steady_clock::now();
		if (!pumpLock || now < nextPump) {
			return;
		}
		nextPump = now + kPumpInterval;
		auto batch = g_work.Take(kMaxWorkPerPump);
		const auto deadline = now + kPumpBudget;
		for (auto& request : batch) {
			if (!g_work.IsCurrent(request.generation)) {
				continue;
			}
			if (std::chrono::steady_clock::now() >= deadline || !ProcessRequest(request)) {
				g_work.Retry(std::move(request));
			}
		}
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
		RollState snapshot;
		{
			std::lock_guard stateLock{ g_stateMutex };
			snapshot = g_state;
		}
		if (a_intfc->OpenRecord(kNPCRecord, kNPCRecordVersion)) {
			a_intfc->WriteRecordData(static_cast<std::uint32_t>(snapshot.npcRolls.size()));
			for (const auto& [actorID, effectID] : snapshot.npcRolls) {
				SavedNPCRoll saved{};
				saved.actorID = actorID;
				saved.baseID = snapshot.npcBases[actorID];
				std::copy_n(effectID.data(), std::min(effectID.size(), kSavedEffectIDLength - 1), saved.effectID);
				a_intfc->WriteRecordData(saved);
			}
		}
		if (a_intfc->OpenRecord(kWorldRecord, 1)) {
			for (const auto id : snapshot.worldRolls) {
				a_intfc->WriteRecordData(id);
			}
		}
		if (a_intfc->OpenRecord(kVendorRecord, 1)) {
			for (const auto& [key, count] : snapshot.vendorSeen) {
				a_intfc->WriteRecordData(SavedVendor{ key.first, key.second, count });
			}
		}
	}

	void RevertData(const F4SE::SerializationInterface*)
	{
		g_work.Reset();
		std::lock_guard stateLock{ g_stateMutex };
		g_state = {};
	}

	// Entries are kept even when the actor or reference is not in memory yet.
	void LoadData(const F4SE::SerializationInterface* a_intfc)
	{
		if (!a_intfc) {
			return;
		}
		RollState restored;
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
					restored.npcRolls[*actorID] = saved.effectID;
					if (saved.baseID) {
						restored.npcBases[*actorID] = a_intfc->ResolveFormID(saved.baseID).value_or(0);
					}
				}
			} else if (type == kWorldRecord && version == 1) {
				for (std::uint32_t i = 0; i < length / sizeof(std::uint32_t); ++i) {
					std::uint32_t id = 0;
					if (a_intfc->ReadRecordData(id) != sizeof(id)) {
						break;
					}
					if (const auto resolved = a_intfc->ResolveFormID(id)) {
						restored.worldRolls.insert(*resolved);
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
						restored.vendorSeen[{ *container, *armor }] = saved.count;
					}
				}
			}
		}
		REX::INFO("restored {} NPC, {} world and {} vendor roll records", restored.npcRolls.size(), restored.worldRolls.size(), restored.vendorSeen.size());
		{
			std::lock_guard stateLock{ g_stateMutex };
			g_state = std::move(restored);
		}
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

	// Engine events can be delivered under an inventory write lock. These
	// callbacks only copy scalar metadata and publish it to our private queue.
	class Events :
		public RE::BSTEventSink<RE::TESContainerChangedEvent>,
		public RE::BSTEventSink<RE::TESEquipEvent>,
		public RE::BSTEventSink<RE::TESObjectLoadedEvent>,
		public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
		RE::BSEventNotifyControl ProcessEvent(const RE::TESContainerChangedEvent& a_event, RE::BSTEventSource<RE::TESContainerChangedEvent>*) override
		{
			// Do not resolve forms or enter the F4SE task queue here.
			if (a_event.oldContainerFormID == kPlayerID && a_event.itemCount > 0) {
				g_work.Enqueue(a_event.newContainerFormID, Core::WorkQueue::kRefresh,
					a_event.baseObjectFormID, static_cast<std::uint32_t>(a_event.itemCount));
			} else {
				g_work.Enqueue(a_event.newContainerFormID);
			}
			g_work.Enqueue(a_event.oldContainerFormID);
			return RE::BSEventNotifyControl::kContinue;
		}

		RE::BSEventNotifyControl ProcessEvent(const RE::TESEquipEvent& a_event, RE::BSTEventSource<RE::TESEquipEvent>*) override
		{
			if (a_event.actor) {
				g_work.Enqueue(a_event.actor->GetFormID());
			}
			return RE::BSEventNotifyControl::kContinue;
		}

		RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent& a_event, RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override
		{
			if (a_event.loaded) {
				g_work.Enqueue(a_event.formID, Core::WorkQueue::kRefresh | Core::WorkQueue::kWorld);
			}
			return RE::BSEventNotifyControl::kContinue;
		}

		RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent& a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
		{
			if (a_event.opening && a_event.menuName == "BarterMenu") {
				g_work.Enqueue(0, Core::WorkQueue::kScanVendors);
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
		} else if (a_message->type == F4SE::MessagingInterface::kPreLoadGame) {
			g_work.Reset();
		} else if (ready && (a_message->type == F4SE::MessagingInterface::kPostLoadGame ||
			       a_message->type == F4SE::MessagingInterface::kNewGame)) {
			g_work.Enqueue(kPlayerID);
			g_work.Enqueue(0, Core::WorkQueue::kScanActors | Core::WorkQueue::kScanVendors);
			g_work.Resume();
		}
	}
}

F4SE_PLUGIN_LOAD(const F4SE::LoadInterface* a_f4se)
{
	F4SE::Init(a_f4se);
	const auto tasks = F4SE::GetTaskInterface();
	if (!tasks || tasks->Version() < F4SE::TaskInterface::kVersion) {
		REX::ERROR("F4SE permanent task interface unavailable");
		return false;
	}
	if (const auto* serialization = F4SE::GetSerializationInterface()) {
		serialization->SetUniqueID(kSerializationID);
		serialization->SetSaveCallback(SaveData);
		serialization->SetLoadCallback(LoadData);
		serialization->SetRevertCallback(RevertData);
	} else {
		REX::WARN("serialization interface unavailable; NPC rolls will not persist between saves");
	}
	if (!F4SE::GetMessagingInterface()->RegisterListener(OnMessage)) {
		return false;
	}
	// Startup only: never register or submit F4SE tasks from an engine event.
	tasks->AddTaskPermanent(PumpWork);
	REX::INFO("deferred inventory work queue installed");
	return true;
}

