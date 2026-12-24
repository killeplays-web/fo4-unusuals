#include <F4SE/F4SE.h>
#include <RE/Fallout.h>
#include <RE/M/MenuOpenCloseEvent.h>
#include <RE/U/UI.h>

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
	constexpr std::uint32_t kNPCRecordVersion = 1;
	constexpr std::size_t   kSavedEffectIDLength = 128;

	const std::filesystem::path kRoot{ "Data/F4SE/Plugins/fo4-unusuals" };
	const std::filesystem::path kEffectDefinitions{ kRoot / "effects" };
	const std::filesystem::path kDropFolder{ "Data/Meshes/fo4-unusuals/Effects" };

	struct Loaded
	{
		Core::Effect      effect;
		RE::BGSArtObject* art{ nullptr };
	};

	struct NPCWornHat
	{
		RE::TESObjectARMO*       armor{ nullptr };
		RE::BGSInventoryItem*    item{ nullptr };
		RE::BGSInventoryItem::Stack* stack{ nullptr };
	};

	struct SavedNPCRoll
	{
		std::uint32_t actorID{ 0 };
		char       effectID[kSavedEffectIDLength]{};
	};

	std::vector<Core::Effect>          g_effects;
	std::vector<Loaded>                g_loaded;
	std::map<std::uint32_t, std::string>  g_npcRolls;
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
					values["node"].empty() ? "HEAD" : values["node"], Core::Number(values, "weight", 1.0F) });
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
		if (const auto fullName = dynamic_cast<const RE::TESFullName*>(a_armor)) {
			return fullName->GetFullName();
		}
		return "";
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
	NPCWornHat FindNPCWornHat(RE::Actor* a_actor)
	{
		NPCWornHat result;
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

	void StopEffects(RE::TESObjectREFR* a_ref)
	{
		const auto lists = RE::ProcessLists::GetSingleton();
		if (!lists) {
			return;
		}
		lists->ForEachModelEffect([a_ref](RE::ModelReferenceEffect* a_effect) {
			const bool ours = std::any_of(g_loaded.begin(), g_loaded.end(),
				[a_effect](const Loaded& a_loaded) { return a_loaded.art && a_loaded.art == a_effect->artObject; });
			if (ours && a_effect->target.get().get() == a_ref) {
				a_effect->finished = true;
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
	}

	void Apply(RE::TESObjectREFR* a_ref, const Loaded& a_loaded, bool a_worn)
	{
		const auto root = a_ref->Get3D();
		if (!root || !a_loaded.art) {
			return;
		}
		RE::NiAVObject* node = nullptr;
		if (a_worn) {
			const auto& wanted = a_loaded.effect.node;
			node = root->GetObjectByName(RE::BSFixedString(wanted.empty() ? "HEAD" : wanted.c_str()));
		}
		a_ref->ApplyArtObject(a_loaded.art, -1.0F, nullptr, false, false, node);
	}

	// Each NPC receives one persistent roll the first time a vanity hat is worn
	// after installation. The saved actor->effect mapping also follows the NPC
	// when they change hats, so changing hats or reloading cells never rerolls them.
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

		NPCWornHat wornHat;
		std::string effectID;
		bool hasHat = false;
		{
			const RE::BSAutoWriteLock lock{ actor->inventoryList->rwLock };
			wornHat = FindNPCWornHat(actor);
			if (wornHat.armor && wornHat.item && wornHat.stack) {
				hasHat = true;
				auto roll = g_npcRolls.find(a_actorID);
				if (roll == g_npcRolls.end()) {
					std::string newEffectID;
					if (!g_effects.empty() && Roll() < g_chance) {
						if (const auto effect = Core::Pick(g_effects, Roll())) {
							newEffectID = effect->id;
						}
					}
					roll = g_npcRolls.emplace(a_actorID, std::move(newEffectID)).first;
					REX::INFO("NPC {:08X} received its one-time hat roll: {}", a_actorID,
						roll->second.empty() ? "no effect" : roll->second);
				}
				effectID = roll->second;

				// Preserve existing item-name overrides. Otherwise write the chosen
				// effect prefix (or plain name for a failed roll) as the NPC's marker.
				if (!wornHat.stack->extra) {
					wornHat.stack->extra = RE::BSTSmartPointer<RE::ExtraDataList>(new RE::ExtraDataList());
				}
				if (!wornHat.stack->extra->HasType<RE::ExtraTextDisplayData>()) {
					const char* current = wornHat.item->GetDisplayFullName(wornHat.stack->extra.get());
					std::string name = current ? current : ArmorName(wornHat.armor);
					if (!effectID.empty()) {
						if (const auto loaded = FindLoadedByID(effectID)) {
							name = loaded->effect.prefix + " " + name;
						}
					}
					if (!name.empty()) {
						wornHat.stack->extra->SetOverrideName(name.c_str());
					}
				}
			}
		}

		if (!hasHat) {
			StopEffects(actor);
			return;
		}
		StopEffects(actor);
		if (const auto loaded = FindLoadedByID(effectID)) {
			Apply(actor, *loaded, true);
		}
	}

	void ProcessPlacedWorldItem(std::uint32_t a_formID)
	{
		// Runtime references (FFxxxxxx), including hats dropped by the player,
		// are deliberately ignored. Only game/plugin-placed references roll.
		if (Core::IsGeneratedReferenceID(a_formID)) {
			return;
		}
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
		if (g_effects.empty()) {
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
		if (!ref->extraList) {
			ref->extraList = RE::BSTSmartPointer<RE::ExtraDataList>(new RE::ExtraDataList());
		}
		ref->extraList->SetOverrideName(name.c_str());  // also records failed rolls
		if (chosen) {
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
			for (auto stack = item.stackData.get(); stack; stack = stack->nextStack.get()) {
				if (stack->extra && stack->extra->HasType<RE::ExtraTextDisplayData>()) {
					continue;
				}
				const char* current = item.GetDisplayFullName(stack->extra.get());
				std::string name = current && *current ? current : ArmorName(armor);
				if (name.empty()) {
					continue;
				}

				const Loaded* chosen = nullptr;
				if (Roll() < g_vendorChance) {
					if (const auto effect = Core::Pick(g_effects, Roll())) {
						chosen = FindLoadedByID(effect->id);
						name = Core::ApplyPrefix(name, effect);
					}
				}
				if (!stack->extra) {
					stack->extra = RE::BSTSmartPointer<RE::ExtraDataList>(new RE::ExtraDataList());
				}
				stack->extra->SetOverrideName(name.c_str());  // records no-effect rolls too
				++rolled;
				if (chosen) {
					REX::INFO("vendor stock {:08X} rolled {}", a_containerID, chosen->effect.id);
				}
			}
		}
		if (rolled) {
			REX::INFO("processed {} vanity-hat stock stacks in vendor container {:08X}", rolled, a_containerID);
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

	void SaveNPCData(const F4SE::SerializationInterface* a_intfc)
	{
		if (!a_intfc || !a_intfc->OpenRecord(kNPCRecord, kNPCRecordVersion)) {
			return;
		}
		const auto count = static_cast<std::uint32_t>(g_npcRolls.size());
		if (!a_intfc->WriteRecordData(count)) {
			return;
		}
		for (const auto& [actorID, effectID] : g_npcRolls) {
			SavedNPCRoll saved{};
			saved.actorID = actorID;
			const auto copyLength = std::min(effectID.size(), kSavedEffectIDLength - 1);
			std::copy_n(effectID.data(), copyLength, saved.effectID);
			if (!a_intfc->WriteRecordData(saved)) {
				REX::WARN("failed to write NPC roll {:08X}", actorID);
				return;
			}
		}
	}

	void LoadNPCData(const F4SE::SerializationInterface* a_intfc)
	{
		if (!a_intfc) {
			return;
		}
		std::map<std::uint32_t, std::string> loadedRolls;
		std::uint32_t type = 0;
		std::uint32_t version = 0;
		std::uint32_t length = 0;
		while (a_intfc->GetNextRecordInfo(type, version, length)) {
			if (type != kNPCRecord || version != kNPCRecordVersion || length < sizeof(std::uint32_t)) {
				continue;
			}
			std::uint32_t count = 0;
			if (a_intfc->ReadRecordData(count) != sizeof(count)) {
				REX::WARN("invalid NPC roll save record");
				continue;
			}
			const auto maxCount = (length - static_cast<std::uint32_t>(sizeof(count))) / static_cast<std::uint32_t>(sizeof(SavedNPCRoll));
			if (count > maxCount) {
				REX::WARN("truncated NPC roll save record ({} entries, maximum {})", count, maxCount);
				continue;
			}
			for (std::uint32_t i = 0; i < count; ++i) {
				SavedNPCRoll saved{};
				if (a_intfc->ReadRecordData(saved) != sizeof(saved)) {
					REX::WARN("failed reading NPC roll record entry {}", i);
					break;
				}
				std::uint32_t resolvedID = 0;
				if (!a_intfc->ResolveFormID(saved.actorID, resolvedID) || !RE::TESForm::GetFormByID<RE::Actor>(resolvedID)) {
					continue;
				}
				const auto effectEnd = std::find(std::begin(saved.effectID), std::end(saved.effectID), '\0');
				loadedRolls[resolvedID] = std::string{ saved.effectID, static_cast<std::size_t>(effectEnd - std::begin(saved.effectID)) };
			}
		}
		g_npcRolls = std::move(loadedRolls);
		REX::INFO("restored {} one-time NPC hat rolls", g_npcRolls.size());
	}

	void RevertNPCData(const F4SE::SerializationInterface*)
	{
		g_npcRolls.clear();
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
			queueActor(a_event.newContainerFormID);
			queueActor(a_event.oldContainerFormID);
			QueueVendorStock(a_event.newContainerFormID);
			QueueVendorStock(a_event.oldContainerFormID);
			return RE::BSEventNotifyControl::kContinue;
		}

		RE::BSEventNotifyControl ProcessEvent(const RE::TESEquipEvent& a_event, RE::BSTEventSource<RE::TESEquipEvent>*) override
		{
			if (a_event.actor && a_event.actor->GetFormID() != kPlayerID) {
				QueueNPC(a_event.actor->GetFormID());
			}
			return RE::BSEventNotifyControl::kContinue;
		}

		RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent& a_event, RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override
		{
			if (a_event.loaded) {
				const auto id = a_event.formID;
				if (id == kPlayerID) {
					// The player is deliberately excluded from all roll/effect paths.
					return RE::BSEventNotifyControl::kContinue;
				}
				if (RE::TESForm::GetFormByID<RE::Actor>(id)) {
					// Dynamic NPC references are still valid NPCs and must not be
					// filtered out by the world-item dropped-reference check.
					QueueNPC(id);
				} else if (!Core::IsGeneratedReferenceID(id)) {
					// Only static game/plugin-placed objects are eligible here; runtime
					// dropped references (including player drops) remain untouched.
					QueueVendorStock(id);
					F4SE::GetTaskInterface()->AddTask([id] { ProcessPlacedWorldItem(id); });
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
			RE::TESContainerChangedEvent::GetEventSource()->RegisterSink(&g_events);
			RE::TESEquipEvent::GetEventSource()->RegisterSink(&g_events);
			RE::TESObjectLoadedEvent::GetEventSource()->RegisterSink(&g_events);
			if (const auto ui = RE::UI::GetSingleton()) {
				ui->RegisterSink<RE::MenuOpenCloseEvent>(&g_events);
			}
		} else if (a_message->type == F4SE::MessagingInterface::kPostLoadGame ||
			       a_message->type == F4SE::MessagingInterface::kNewGame) {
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
		serialization->SetSaveCallback(SaveNPCData);
		serialization->SetLoadCallback(LoadNPCData);
		serialization->SetRevertCallback(RevertNPCData);
	} else {
		REX::WARN("serialization interface unavailable; NPC rolls will not persist between saves");
	}
	return F4SE::GetMessagingInterface()->RegisterListener(OnMessage);
}
