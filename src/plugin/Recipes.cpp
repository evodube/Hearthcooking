// Hearthcooking - cook by hand in Skyrim Special Edition.
// Copyright (C) 2026 evodube. GPL-3.0 (LICENSE.txt).
#include "Recipes.h"
#include "Lang.h"
#include "Config.h"
#include "Ini.h"

#include "EspIds.h"

#include <unordered_set>

namespace Recipes
{
	namespace
	{
		std::vector<std::unique_ptr<Recipe>> g_recipes;
		std::mutex                           g_mtx;

		// the tiered dishes: (the game's dish, tier) -> one of our empty dishes
		struct Slot
		{
			RE::FormID base = 0;
			hc::Tier   tier = hc::Tier::Plain;
			bool       used = false;
			std::vector<RE::Effect*> ours;  // the effects we made for it
			std::vector<RE::BGSKeyword*> keywords;
		};
		std::array<Slot, EspIds::kDishSlots> g_slots;
		// Effects a dish no longer has are never freed: an effect running on the player (eaten an hour ago) points at
		// the effect it came from, and freeing it under that would be a crash. A few bytes a dish, once.
		std::vector<RE::Effect*> g_retired;
		// The dishes were made from the save being loaded before the game read it (see PreLoad): the co-save's load and
		// the revert must leave them as they are
		bool g_preloaded = false;
		std::unordered_map<RE::FormID, std::uint8_t> g_best;  // the game's dish -> the best tier made (+1; 0 none)

		std::string Lower(std::string a_s)
		{
			std::transform(a_s.begin(), a_s.end(), a_s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return a_s;
		}
		bool Has(const std::string& a_lower, std::initializer_list<const char*> a_words)
		{
			for (const char* w : a_words) {
				if (a_lower.find(w) != std::string::npos) {
					return true;
				}
			}
			return false;
		}

		RE::AlchemyItem* SlotForm(int a_k)
		{
			auto* dh = RE::TESDataHandler::GetSingleton();
			return dh ? dh->LookupForm<RE::AlchemyItem>(EspIds::kFirstDish + static_cast<RE::FormID>(a_k), EspIds::kPlugin) : nullptr;
		}

		// A plugin's short name: the game and its DLC, Creation Club and the unofficial patches are "Vanilla"; the
		// well-known food mods by the names people call them; anything else by its file name
		std::string ShortName(const RE::TESFile* a_f)
		{
			if (!a_f) {
				return Tr("Vanilla");
			}
			const std::string file = a_f->GetFilename().data();
			const std::string low = Lower(file);
			for (const char* v : { "skyrim.esm", "update.esm", "dawnguard.esm", "hearthfires.esm", "dragonborn.esm" }) {
				if (low == v) {
					return Tr("Vanilla");
				}
			}
			if ((low.rfind("cc", 0) == 0 && low.find("sse0") != std::string::npos) || low.find("unofficial skyrim") != std::string::npos) {
				return Tr("Vanilla");
			}
			static const std::pair<const char*, const char*> kKnown[] = { { "complete alchemy & cooking overhaul", "CACO" }, { "gourmet", "Gourmet" },
				{ "legacyofthedragonborn", "LotD" }, { "hunterborn", "Hunterborn" }, { "bsheartland", "Bruma" }, { "bsassets", "Bruma" },
				{ "campfire", "Campfire" }, { "frostfall", "Frostfall" }, { "sunhelm", "SunHelm" }, { "ineed", "iNeed" },
				{ "realisticneeds", "RND" }, { "hearthcooking", "Hearthcooking" } };
			for (const auto& [k, v] : kKnown) {
				if (low.find(k) != std::string::npos) {
					return v;
				}
			}
			const auto dot = file.find_last_of('.');
			return dot == std::string::npos ? file : file.substr(0, dot);
		}

		// Merged patches made by tools: they carry everything, so they don't count as an edit
		bool IsMergePatch(const RE::TESFile* a_f)
		{
			const std::string low = a_f ? Lower(a_f->GetFilename().data()) : std::string();
			return low.find("bashed patch") != std::string::npos || low.find("smashed patch") != std::string::npos ||
			       low.find("synthesis") != std::string::npos || low == "zpatch.esp";
		}

		// Where a recipe is from, and the last mod that changed it, if one did
		std::string SourceOf(const RE::TESForm* a_form)
		{
			const auto* files = a_form ? a_form->sourceFiles.array : nullptr;
			const std::string origin = ShortName(a_form ? a_form->GetFile(0) : nullptr);
			if (!files || files->size() < 2) {
				return origin;
			}
			for (auto i = static_cast<std::int64_t>(files->size()) - 1; i >= 1; --i) {
				const auto* f = (*files)[static_cast<std::uint32_t>(i)];
				if (!f || IsMergePatch(f)) {
					continue;
				}
				const std::string by = ShortName(f);
				return by == origin ? origin : TrF("{}, edited by {}", origin, by);
			}
			return origin;
		}

		float ValueMult(hc::Tier t) { return t == hc::Tier::Burnt ? 0.25f : t == hc::Tier::Hearty ? 1.5f : t == hc::Tier::Masterwork ? 2.5f : 1.0f; }
		float MagMult(hc::Tier t) { return t == hc::Tier::Burnt ? 0.5f : t == hc::Tier::Hearty ? 1.5f : t == hc::Tier::Masterwork ? 2.0f : 1.0f; }
		float DurMult(hc::Tier t) { return t == hc::Tier::Burnt ? 0.5f : t == hc::Tier::Hearty ? 1.5f : t == hc::Tier::Masterwork ? 2.0f : 1.0f; }

		// Makes slot a_k a copy of the game's dish at a tier
		bool Bind(int a_k, RE::AlchemyItem* a_base, hc::Tier a_tier)
		{
			auto* s = SlotForm(a_k);
			if (!s || !a_base) {
				return false;
			}
			auto& slot = g_slots[a_k];
			if (slot.used && slot.base == a_base->GetFormID() && slot.tier == a_tier && !s->effects.empty()) {
				return true;  // already this dish (made before the game read the save): left alone, its effects in use
			}
			const std::string name = TrF("{} {}", Tr(hc::TierName(a_tier)), a_base->GetName());  // ("Masterwork Venison Stew": the order's the translation's)
			s->fullName = name.c_str();
			s->SetModel(a_base->GetModel());
			s->alternateTextures = a_base->alternateTextures;
			s->numAlternateTextures = a_base->numAlternateTextures;
			s->weight = a_base->weight;
			s->data = a_base->data;
			const auto value = (std::max)(1, static_cast<int>(std::lround(a_base->GetGoldValue() * ValueMult(a_tier))));
			s->data.costOverride = value;
			s->data.flags.set(RE::AlchemyItem::AlchemyFlag::kCostOverride);
			s->pickupSound = a_base->pickupSound;
			s->putdownSound = a_base->putdownSound;
			s->equipSlot = a_base->equipSlot;
			// the effects: stronger and longer, or weaker and shorter
			s->effects.clear();
			g_retired.insert(g_retired.end(), slot.ours.begin(), slot.ours.end());
			slot.ours.clear();
			// (burnt: half as strong and half as long. Never none: the game's item card reads a potion's strongest
			// effect without checking, and a dish with no effects crashes the inventory)
			for (auto* e : a_base->effects) {
				if (!e || !e->baseEffect) {
					continue;
				}
				auto* n = new RE::Effect();
				n->effectItem = e->effectItem;
				n->effectItem.magnitude = e->effectItem.magnitude * MagMult(a_tier);
				n->effectItem.duration = static_cast<std::uint32_t>(std::lround(e->effectItem.duration * DurMult(a_tier)));
				n->baseEffect = e->baseEffect;
				n->cost = e->cost * ValueMult(a_tier);
				s->effects.push_back(n);
				slot.ours.push_back(n);
			}
			if (s->effects.empty()) {
				// a dish from a food mod with no effect the game can read: borrow the first food's that has one, weak
				// and short, so the item card never meets an empty list
				static RE::Effect* s_any = [] {
					if (auto* dh = RE::TESDataHandler::GetSingleton()) {
						for (auto* f : dh->GetFormArray<RE::AlchemyItem>()) {
							if (f && f->IsFood() && !f->effects.empty() && f->effects[0] && f->effects[0]->baseEffect) {
								return f->effects[0];
							}
						}
					}
					return static_cast<RE::Effect*>(nullptr);
				}();
				if (s_any) {
					auto* n = new RE::Effect();
					n->effectItem = s_any->effectItem;
					n->effectItem.magnitude = (std::max)(1.0f, s_any->effectItem.magnitude * 0.25f);
					n->effectItem.duration = 0;
					n->baseEffect = s_any->baseEffect;
					n->cost = 0.0f;
					s->effects.push_back(n);
					slot.ours.push_back(n);
					spdlog::warn("Dish {:03}: {} has no effects; gave it a small one so the inventory can show it", a_k, a_base->GetName());
				}
			}
			s->hostileCount = a_base->hostileCount;
			s->avEffectSetting = a_base->avEffectSetting;
			// its keywords (VendorItemFood and the rest), so merchants and other mods see food
			if (!slot.keywords.empty()) {
				s->RemoveKeywords(slot.keywords);
				slot.keywords.clear();
			}
			std::vector<RE::BGSKeyword*> add;
			for (std::uint32_t i = 0; i < a_base->numKeywords; ++i) {
				if (auto* kw = a_base->keywords[i]; kw && !s->HasKeyword(kw)) {
					add.push_back(kw);
				}
			}
			if (!add.empty()) {
				s->AddKeywords(add);
				slot.keywords = add;
			}
			slot.base = a_base->GetFormID();
			slot.tier = a_tier;
			slot.used = true;
			spdlog::info("Dish {:03}: {} ({:08X}), worth {}", a_k, name, slot.base, value);
			return true;
		}

		int SlotFor(RE::FormID a_base, hc::Tier a_tier)
		{
			for (int k = 0; k < EspIds::kDishSlots; ++k) {
				if (g_slots[k].used && g_slots[k].base == a_base && g_slots[k].tier == a_tier) {
					return k;
				}
			}
			return -1;
		}

		Role RoleOf(const Recipe& a_r, RE::TESBoundObject* a_form, const std::string& a_key)
		{
			const auto& low = a_key;  // the name and the model's words, so a translated name is still known
			if (Has(low, { "salt" })) {
				return Role::Salt;
			}
			if (a_r.flow == hc::Flow::Oven) {
				if (Has(low, { "flour", "butter", "milk", "egg", "yeast", "water", "lard", "sack" })) {
					return Role::Dough;
				}
				return Role::Filling;
			}
			// poured or sprinkled in, never cut (a jug of milk is "raw food" to the game)
			if (Has(low, { "milk", "ale", "wine", "mead", "water", "jug", "bottle", "honey", "sugar", "berries", "grapes", "juice", "broth" })) {
				return Role::Toss;
			}
			// solid food: anything raw, and the vegetables, cheeses and meats by name
			bool solid = false;
			if (auto* kwf = a_form ? a_form->As<RE::BGSKeywordForm>() : nullptr) {
				solid = kwf->HasKeywordString("VendorItemFoodRaw");
			}
			solid = solid || Has(low, { "leek", "potato", "cabbage", "carrot", "tomato", "gourd", "apple", "pear", "garlic", "onion", "yam",
										 "cheese", "beef", "venison", "horker", "mammoth", "goat", "horse", "chicken", "pheasant", "rabbit",
										 "dog", "mudcrab", "salmon", "fish", "clam", "meat", "leg", "haunch", "breast", "steak", "boar",
										 "slaughterfish", "eggplant", "pumpkin", "turnip", "radish", "corn", "larva" });
			if (a_r.flow == hc::Flow::Spit) {
				return solid ? Role::Meat : Role::Toss;
			}
			return solid ? Role::Chop : Role::Toss;
		}

		// Hearthfire's baking things by what they are: butter wears the stews' mesh, so in a translated game neither its
		// name nor its model says butter
		const char* KnownWord(RE::TESBoundObject* a_form)
		{
			auto* dh = RE::TESDataHandler::GetSingleton();
			static constexpr std::pair<RE::FormID, const char*> kKnown[] = { { 0x353C, "butter" }, { 0x3534, "milk" }, { 0x3538, "flour" } };
			for (const auto& [id, word] : kKnown) {
				if (dh && a_form && dh->LookupForm(id, "HearthFires.esm") == a_form) {
					return word;
				}
			}
			return nullptr;
		}

		// The game's plain Bread: by its name, or Skyrim.esm's own by its model (Bread01A) in a translated game. A mod's
		// loaf only by its name
		bool PlainBread(RE::TESBoundObject* a_form, const std::string& a_name, const std::string& a_key)
		{
			return Lower(a_name) == "bread" || ((a_form->GetFormID() >> 24) == 0 && a_key.find(" | bread") != std::string::npos);
		}

		std::string ModelOf(RE::TESBoundObject* a_form)
		{
			auto* m = a_form ? a_form->As<RE::TESModel>() : nullptr;
			const char* p = m ? m->GetModel() : nullptr;
			return p ? p : "";
		}

		void Build()
		{
			auto* dh = RE::TESDataHandler::GetSingleton();
			if (!dh) {
				return;
			}
			g_recipes.clear();
			int pot = 0, spit = 0, oven = 0;
			for (auto* cobj : dh->GetFormArray<RE::BGSConstructibleObject>()) {
				if (!cobj || !cobj->benchKeyword || !cobj->createdItem) {
					continue;
				}
				const std::string bench = cobj->benchKeyword->GetFormEditorID();
				const bool        isOven = bench == "BYOHCraftingOven";
				if (bench != "CraftingCookpot" && !isOven) {
					continue;
				}
				auto* result = cobj->createdItem->As<RE::TESBoundObject>();
				if (!result || !result->GetName() || !*result->GetName()) {
					continue;
				}
				// recipes left out (Hearthcooking.ini [Recipes] Skip, names separated by commas): they cook the game's way
				{
					const std::string skip = Lower(Config::IniFile().Get("Recipes", "Skip", "Cookie,Muffin")), name = Lower(result->GetName());
					bool skipped = false;
					std::size_t from = 0;
					while (from <= skip.size()) {
						auto to = skip.find(',', from);
						if (to == std::string::npos) {
							to = skip.size();
						}
						std::string w = skip.substr(from, to - from);
						while (!w.empty() && w.front() == ' ') {
							w.erase(w.begin());
						}
						while (!w.empty() && (w.back() == ' ' || w.back() == ';')) {
							w.pop_back();
						}
						skipped |= !w.empty() && name == w;
						from = to + 1;
					}
					if (skipped) {
						continue;
					}
				}
				auto r = std::make_unique<Recipe>();
				r->cobj = cobj;
				r->result = result;
				r->name = result->GetName();
				r->source = SourceOf(cobj);
				r->key = MatchKey(r->name, ModelOf(result));
				r->bread = PlainBread(result, r->name, r->key);
				r->makes = (std::max)(1, static_cast<int>(cobj->data.numConstructed));
				const auto& low = r->key;
				if (low.find("garlic bread") != std::string::npos) {
					r->makes = (std::max)(r->makes, 5);  // a loaf cut into five slices: five of it
				}
				if (low.find("stew") != std::string::npos || low.find("soup") != std::string::npos || low.find("sauce") != std::string::npos) {
					r->makes = (std::max)(r->makes, 3);  // a whole pot of it: three
				}
				// a pie is baked, wherever the game has it made (its Chaurus Pie is a cooking pot's)
				const bool toOven = isOven || Has(low, { " pie", "pie " }) || low.rfind("pie", 0) == 0 || (low.size() >= 3 && low.compare(low.size() - 3, 3, "pie") == 0);
				r->oven = toOven;
				if (toOven) {
					r->flow = hc::Flow::Oven;
					r->pie = Has(low, { "pie", "crostata", "tart", "pastry", "dumpling" });
				} else {
					r->flow = Has(low, { "grilled", "cooked", "roast", "steak", "haunch", "chop", "seared", "skewer", "leg of", "charred", "baked", "spit", "larva" }) &&
					                  !Has(low, { "stew", "soup", "chowder", "fondue" })
					              ? hc::Flow::Spit
					              : hc::Flow::Pot;
				}
				cobj->requiredItems.ForEachContainerObject([&](RE::ContainerObject& a_e) {
					if (a_e.obj && a_e.count > 0) {
						Ingredient in;
						in.form = a_e.obj;
						in.name = a_e.obj->GetName() ? a_e.obj->GetName() : "?";
						in.model = ModelOf(a_e.obj);
						in.key = MatchKey(in.name, in.model);
						if (const char* ed = a_e.obj->GetFormEditorID(); ed && *ed) {
							in.key += " " + Lower(ed);  // (its Editor ID too, when the game keeps them)
						}
						if (const char* w = KnownWord(a_e.obj)) {
							in.key += std::string(" ") + w;
						}
						in.bread = PlainBread(a_e.obj, in.name, in.key);
						in.count = a_e.count;
						r->ings.push_back(std::move(in));
					}
					return RE::BSContainer::ForEachResult::kContinue;
				});
				if (r->ings.empty()) {
					continue;
				}
				for (auto& in : r->ings) {
					in.role = RoleOf(*r, in.form, in.key);
					r->salted |= in.role == Role::Salt;
					r->dough |= in.role == Role::Dough;
				}
				// (as the kitchen has it: a loaf among its things, and no flour)
				r->topped = r->flow == hc::Flow::Oven && !r->pie && std::any_of(r->ings.begin(), r->ings.end(), [](const Ingredient& i) { return i.bread; }) &&
				            std::none_of(r->ings.begin(), r->ings.end(), [](const Ingredient& i) { return i.key.find("flour") != std::string::npos; });
				// a roast with nothing to put on the spit is a stew after all
				if (r->flow == hc::Flow::Spit && std::none_of(r->ings.begin(), r->ings.end(), [](const Ingredient& i) { return i.role == Role::Meat; })) {
					r->flow = hc::Flow::Pot;
					for (auto& in : r->ings) {
						in.role = RoleOf(*r, in.form, in.key);
					}
				}
				if (r->flow == hc::Flow::Pot) {
					++pot;
				} else if (r->flow == hc::Flow::Spit) {
					++spit;
				} else {
					++oven;
				}
				std::string list;
				for (const auto& in : r->ings) {
					static constexpr const char* kRole[] = { "chop", "toss", "salt", "spit", "dough", "filling" };
					list += fmt::format("{}{} x{} ({})", list.empty() ? "" : ", ", in.name, in.count, kRole[static_cast<int>(in.role)]);
				}
				spdlog::info("Recipe: {} x{} [{}{}] <- {}", r->name, r->makes, r->flow == hc::Flow::Pot ? "pot" : r->flow == hc::Flow::Spit ? "spit" : "oven",
					r->pie ? ", pie" : "", list);
				g_recipes.push_back(std::move(r));
			}
			spdlog::info("Recipes: {} for the pot, {} for the spit, {} for the oven", pot, spit, oven);
		}

		class EatWatch final : public RE::BSTEventSink<RE::TESEquipEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::TESEquipEvent* a_e, RE::BSTEventSource<RE::TESEquipEvent>*) override
			{
				if (!a_e || !a_e->equipped || !a_e->actor || a_e->actor.get() != RE::PlayerCharacter::GetSingleton() || !IsBurnt(a_e->baseObject)) {
					return RE::BSEventNotifyControl::kContinue;
				}
				SKSE::GetTaskInterface()->AddTask([] {
					if (auto* pc = RE::PlayerCharacter::GetSingleton()) {
						pc->AsActorValueOwner()->DamageActorValue(RE::ActorValue::kStamina, 20.0f);
						RE::SendHUDMessage::ShowHUDMessage("That was burnt.");
					}
				});
				return RE::BSEventNotifyControl::kContinue;
			}
		};
	}

	void OnDataLoaded()
	{
		std::lock_guard lk(g_mtx);
		Build();
		int found = 0;
		for (int k = 0; k < EspIds::kDishSlots; ++k) {
			found += SlotForm(k) != nullptr;
		}
		if (found < EspIds::kDishSlots) {
			spdlog::error("Only {} of the {} dishes are in {} - is the plugin enabled?", found, EspIds::kDishSlots, EspIds::kPlugin);
		}
	}

	std::string MatchKey(const std::string& a_name, const std::string& a_model)
	{
		// the model's file name in words: "Clutter\\Ingredients\\SaltPile.nif" -> "salt pile", "RawBeef01" -> "raw beef"
		std::string stem = a_model;
		if (const auto sl = stem.find_last_of("\\/"); sl != std::string::npos) {
			stem = stem.substr(sl + 1);
		}
		if (const auto dot = stem.find_last_of('.'); dot != std::string::npos) {
			stem = stem.substr(0, dot);
		}
		std::string words;
		for (std::size_t i = 0; i < stem.size(); ++i) {
			const unsigned char c = static_cast<unsigned char>(stem[i]);
			if (std::isupper(c) && i > 0 && std::islower(static_cast<unsigned char>(stem[i - 1]))) {
				words += ' ';
			}
			words += (c == '_' || c == '-' || std::isdigit(c)) ? ' ' : static_cast<char>(std::tolower(c));
		}
		return Lower(a_name) + " | " + words;
	}

	std::vector<std::string> AllNames()
	{
		std::lock_guard          lk(g_mtx);
		std::vector<std::string> out;
		for (const auto& r : g_recipes) {
			out.push_back(r->name);
			out.push_back(r->source);
			for (const auto& in : r->ings) {
				out.push_back(in.name);
			}
		}
		return out;
	}

	std::vector<const Recipe*> ForStation(bool a_oven)
	{
		std::lock_guard            lk(g_mtx);
		std::vector<const Recipe*> out;
		for (const auto& r : g_recipes) {
			if (r->oven == a_oven && Known(*r)) {
				out.push_back(r.get());
			}
		}
		std::vector<std::pair<int, const Recipe*>> keyed;
		for (auto* r : out) {
			keyed.emplace_back(CanMake(*r) > 0 ? 0 : 1, r);
		}
		std::stable_sort(keyed.begin(), keyed.end(), [](const auto& a, const auto& b) { return a.first != b.first ? a.first < b.first : a.second->name < b.second->name; });
		out.clear();
		for (const auto& [k, r] : keyed) {
			out.push_back(r);
		}
		return out;
	}

	bool Known(const Recipe& a_r)
	{
		auto* pc = RE::PlayerCharacter::GetSingleton();
		return pc && a_r.cobj && (!a_r.cobj->conditions.head || a_r.cobj->conditions.IsTrue(pc, pc));
	}

	// What stands in for a thing in a recipe: the thing itself, and every dish of ours made from it (a Masterwork
	// Bread is still bread), the plainer first - the order they're used up in
	std::vector<RE::TESBoundObject*> StandIns(RE::TESBoundObject* a_form)
	{
		std::vector<RE::TESBoundObject*> out;
		if (!a_form) {
			return out;
		}
		out.push_back(a_form);
		for (int t = static_cast<int>(hc::Tier::Burnt); t <= static_cast<int>(hc::Tier::Masterwork); ++t) {
			for (int k = 0; k < EspIds::kDishSlots; ++k) {
				if (g_slots[k].used && g_slots[k].base == a_form->GetFormID() && static_cast<int>(g_slots[k].tier) == t) {
					if (auto* f = SlotForm(k)) {
						out.push_back(f);
					}
				}
			}
		}
		return out;
	}

	int Held(RE::TESBoundObject* a_form)
	{
		auto* pc = RE::PlayerCharacter::GetSingleton();
		if (!pc || !a_form) {
			return 0;
		}
		const auto ins = StandIns(a_form);
		const auto counts = pc->GetInventoryCounts([&ins](RE::TESBoundObject& a_o) { return std::find(ins.begin(), ins.end(), &a_o) != ins.end(); });
		int n = 0;
		for (const auto& [f, c] : counts) {
			n += (std::max)(0, c);
		}
		return n;
	}

	int CanMake(const Recipe& a_r)
	{
		int n = 1 << 20;
		for (const auto& in : a_r.ings) {
			n = (std::min)(n, Held(in.form) / (std::max)(1, in.count));
		}
		return n == (1 << 20) ? 0 : n;
	}

	void Consume(const Recipe& a_r)
	{
		auto* pc = RE::PlayerCharacter::GetSingleton();
		if (!pc) {
			return;
		}
		for (const auto& in : a_r.ings) {
			// the thing itself first, then our dishes of it, plainest first
			int left = in.count;
			for (auto* f : StandIns(in.form)) {
				if (left <= 0) {
					break;
				}
				const auto counts = pc->GetInventoryCounts([f](RE::TESBoundObject& a_o) { return &a_o == f; });
				const auto it = counts.find(f);
				const int  have = it == counts.end() ? 0 : (std::max)(0, it->second);
				const int  take = (std::min)(have, left);
				if (take > 0) {
					pc->RemoveItem(f, take, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
					left -= take;
				}
			}
		}
	}

	RE::TESBoundObject* Give(const Recipe& a_r, hc::Tier a_tier)
	{
		auto* pc = RE::PlayerCharacter::GetSingleton();
		if (!pc || !a_r.result) {
			return nullptr;
		}
		RE::TESBoundObject* item = a_r.result;
		{
			std::lock_guard lk(g_mtx);
			auto*           base = a_r.result->As<RE::AlchemyItem>();
			if (a_tier != hc::Tier::Plain && base) {
				int k = SlotFor(base->GetFormID(), a_tier);
				if (k < 0) {
					for (int j = 0; j < EspIds::kDishSlots; ++j) {
						if (!g_slots[j].used) {
							k = j;
							break;
						}
					}
					if (k < 0 || !Bind(k, base, a_tier)) {
						spdlog::warn("No dish left for {} {}: giving the plain one", hc::TierName(a_tier), a_r.name);
						k = -1;
					}
				}
				if (k >= 0) {
					item = SlotForm(k);
				}
			}
			auto& best = g_best[a_r.result->GetFormID()];
			best = static_cast<std::uint8_t>((std::max)(static_cast<int>(best), static_cast<int>(a_tier) + 1));
		}
		pc->AddObjectToContainer(item, nullptr, a_r.makes, nullptr);
		return item;
	}

	hc::Tier Best(const Recipe& a_r, bool& a_any)
	{
		std::lock_guard lk(g_mtx);
		const auto      it = g_best.find(a_r.result ? a_r.result->GetFormID() : 0);
		a_any = it != g_best.end() && it->second > 0;
		return a_any ? static_cast<hc::Tier>(it->second - 1) : hc::Tier::Plain;
	}

	bool IsBurnt(RE::FormID a_form)
	{
		std::lock_guard lk(g_mtx);
		for (int k = 0; k < EspIds::kDishSlots; ++k) {
			if (g_slots[k].used && g_slots[k].tier == hc::Tier::Burnt) {
				if (auto* f = SlotForm(k); f && f->GetFormID() == a_form) {
					return true;
				}
			}
		}
		return false;
	}

	void InstallEatWatch()
	{
		static EatWatch s_watch;
		if (auto* src = RE::ScriptEventSourceHolder::GetSingleton()) {
			src->AddEventSink<RE::TESEquipEvent>(&s_watch);
		}
	}

	// ---------------------------------------------------------------- co-save
	void Save(SKSE::SerializationInterface* a_intfc)
	{
		std::lock_guard lk(g_mtx);
		if (a_intfc->OpenRecord('HCDS', 1)) {
			std::uint32_t n = 0;
			for (const auto& s : g_slots) {
				n += s.used;
			}
			a_intfc->WriteRecordData(n);
			for (int k = 0; k < EspIds::kDishSlots; ++k) {
				const auto& s = g_slots[k];
				if (!s.used) {
					continue;
				}
				const std::uint16_t slot = static_cast<std::uint16_t>(k);
				const std::uint8_t  tier = static_cast<std::uint8_t>(s.tier);
				a_intfc->WriteRecordData(slot);
				a_intfc->WriteRecordData(tier);
				a_intfc->WriteRecordData(s.base);
			}
		}
		// the same dishes by plugin name and local ID, read before the game loads the save (PreLoad), when the save's
		// load order isn't known yet
		if (a_intfc->OpenRecord('HCDN', 1)) {
			std::uint32_t n = 0;
			for (const auto& s : g_slots) {
				n += s.used;
			}
			a_intfc->WriteRecordData(n);
			for (int k = 0; k < EspIds::kDishSlots; ++k) {
				const auto& s = g_slots[k];
				if (!s.used) {
					continue;
				}
				auto*             f = RE::TESForm::LookupByID(s.base);
				const auto*       file = f ? f->GetFile(0) : nullptr;
				const std::string plugin = file ? std::string(file->GetFilename()) : std::string();
				const std::uint16_t slot = static_cast<std::uint16_t>(k);
				const std::uint8_t  tier = static_cast<std::uint8_t>(s.tier);
				const std::uint8_t  len = static_cast<std::uint8_t>((std::min)(plugin.size(), std::size_t(255)));
				const std::uint32_t local = f ? f->GetLocalFormID() : 0;
				a_intfc->WriteRecordData(slot);
				a_intfc->WriteRecordData(tier);
				a_intfc->WriteRecordData(len);
				a_intfc->WriteRecordData(plugin.data(), len);
				a_intfc->WriteRecordData(local);
			}
		}
		if (a_intfc->OpenRecord('HCBT', 1)) {
			const std::uint32_t n = static_cast<std::uint32_t>(g_best.size());
			a_intfc->WriteRecordData(n);
			for (const auto& [id, t] : g_best) {
				a_intfc->WriteRecordData(id);
				a_intfc->WriteRecordData(t);
			}
		}
	}

	void RedrawPlaced()
	{
		// Dishes of ours set out in the world (on a shelf, a table) were drawn as the game loaded, before the co-save made
		// their forms into copies of the game's dishes: drawn as the empty dish's bowl, with nothing to take hold of. Off
		// and on again, so they're drawn as what they are now
		std::unordered_set<RE::FormID> ours;
		{
			std::lock_guard lk(g_mtx);
			for (int k = 0; k < EspIds::kDishSlots; ++k) {
				if (g_slots[k].used) {
					if (auto* f = SlotForm(k)) {
						ours.insert(f->GetFormID());
					}
				}
			}
		}
		auto* tes = RE::TES::GetSingleton();
		if (ours.empty() || !tes) {
			return;
		}
		std::vector<RE::ObjectRefHandle> refs;
		tes->ForEachReference([&](RE::TESObjectREFR* a_r) {
			auto* b = a_r ? a_r->GetBaseObject() : nullptr;
			if (b && ours.count(b->GetFormID()) && !a_r->IsDisabled() && a_r->Is3DLoaded()) {
				refs.push_back(a_r->CreateRefHandle());
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
		if (refs.empty()) {
			return;
		}
		spdlog::info("Drawing again {} dish(es) of ours set out nearby (drawn before they were made)", refs.size());
		SKSE::GetTaskInterface()->AddTask([refs]() {
			for (const auto& h : refs) {
				if (auto r = h.get(); r && !r->IsDisabled()) {
					r->Disable();
					r->Enable(false);
				}
			}
		});
	}

	void Load(SKSE::SerializationInterface* a_intfc)
	{
		std::lock_guard lk(g_mtx);
		std::uint32_t   type = 0, version = 0, length = 0;
		while (a_intfc->GetNextRecordInfo(type, version, length)) {
			if (type == 'HCDS') {
				std::uint32_t n = 0;
				a_intfc->ReadRecordData(n);
				int bound = 0;
				for (std::uint32_t i = 0; i < n; ++i) {
					std::uint16_t slot = 0;
					std::uint8_t  tier = 0;
					RE::FormID    base = 0, fixed = 0;
					a_intfc->ReadRecordData(slot);
					a_intfc->ReadRecordData(tier);
					a_intfc->ReadRecordData(base);
					if (slot >= EspIds::kDishSlots || !a_intfc->ResolveFormID(base, fixed)) {
						continue;
					}
					auto* form = RE::TESForm::LookupByID<RE::AlchemyItem>(fixed);
					if (form && Bind(slot, form, static_cast<hc::Tier>((std::min)(tier, std::uint8_t(3))))) {
						++bound;
					} else {
						// the dish's mod is gone: keep the slot taken so it isn't given to another dish
						g_slots[slot].used = true;
						g_slots[slot].base = fixed;
						g_slots[slot].tier = static_cast<hc::Tier>(tier);
					}
				}
				spdlog::info("Loaded {} cooked dishes{}", bound, g_preloaded ? " (made before the game read the save)" : "");
			} else if (type == 'HCBT') {
				std::uint32_t n = 0;
				a_intfc->ReadRecordData(n);
				g_best.clear();
				for (std::uint32_t i = 0; i < n; ++i) {
					RE::FormID   id = 0, fixed = 0;
					std::uint8_t t = 0;
					a_intfc->ReadRecordData(id);
					a_intfc->ReadRecordData(t);
					if (a_intfc->ResolveFormID(id, fixed)) {
						g_best[fixed] = t;
					}
				}
			}
		}
	}

	void Revert()
	{
		std::lock_guard lk(g_mtx);
		if (g_preloaded) {
			g_best.clear();
			return;  // the dishes are already the loading save's (PreLoad)
		}
		ClearSlots();
		g_best.clear();
	}

	void ClearSlots()
	{
		for (int k = 0; k < EspIds::kDishSlots; ++k) {
			auto& s = g_slots[k];
			if (!s.used) {
				continue;
			}
			if (auto* f = SlotForm(k)) {
				f->fullName = "Hearthcooking Dish";
				f->effects.clear();
				if (!s.keywords.empty()) {
					f->RemoveKeywords(s.keywords);
				}
			}
			g_retired.insert(g_retired.end(), s.ours.begin(), s.ours.end());
			s = Slot{};
		}
	}

	void EndLoad() { g_preloaded = false; }

	// ---------------------------------------------------------------- before the game reads a save
	// The game restores the effects running on the player as it reads the save, each pointing at the dish it came
	// from. Our dishes are empty records in Hearthcooking.esp, filled from the co-save, and SKSE reads the co-save only
	// after the game has read the save: so a Masterwork soup eaten before saving came back with no effects, its effect
	// was dropped, and what it had added to health or stamina stayed for good. So the co-save is read here first, by
	// hand, and the dishes are made before the game reads the save.
	void PreLoad(const char* a_save)
	{
		std::lock_guard lk(g_mtx);
		g_preloaded = false;
		if (!a_save || !*a_save) {
			return;
		}
		std::string name = a_save;
		if (name.size() > 4 && Lower(name.substr(name.size() - 4)) == ".ess") {
			name.resize(name.size() - 4);
		}
		std::string saves = "Saves\\";
		if (auto* ini = RE::INISettingCollection::GetSingleton()) {
			if (auto* set = ini->GetSetting("sLocalSavePath:General"); set && set->GetString() && *set->GetString()) {
				saves = set->GetString();
			}
		}
		auto dir = SKSE::log::log_directory();
		if (!dir) {
			return;
		}
		const auto path = dir->parent_path() / saves / (name + ".skse");
		std::ifstream f(path, std::ios::binary);
		if (!f) {
			spdlog::info("Before loading {}: no co-save at {}", name, path.string());
			return;
		}
		std::vector<char> buf((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
		std::size_t       at = 0;
		auto              u32 = [&](std::uint32_t& a_v) {
			if (at + 4 > buf.size()) {
				return false;
			}
			std::memcpy(&a_v, buf.data() + at, 4);
			at += 4;
			return true;
		};
		// SKSE's co-save: a header (signature, format, SKSE version, game version, plugin count), then per plugin
		// (its ID, chunk count, length) its chunks (type, version, length, data)
		std::uint32_t sig = 0, fmt = 0, skse = 0, game = 0, plugins = 0;
		if (!u32(sig) || !u32(fmt) || !u32(skse) || !u32(game) || !u32(plugins)) {
			return;
		}
		const char* names = nullptr;
		std::size_t namesLen = 0;
		const char* raw = nullptr;
		std::size_t rawLen = 0;
		for (std::uint32_t p = 0; p < plugins; ++p) {
			std::uint32_t id = 0, chunks = 0, plen = 0;
			if (!u32(id) || !u32(chunks) || !u32(plen)) {
				return;
			}
			const std::size_t end = at + plen;
			if (end > buf.size()) {
				return;
			}
			if (id == 'HCOK') {
				for (std::uint32_t c = 0; c < chunks && at + 12 <= end; ++c) {
					std::uint32_t type = 0, ver = 0, len = 0;
					u32(type), u32(ver), u32(len);
					if (at + len > end) {
						break;
					}
					if (type == 'HCDN') {
						names = buf.data() + at, namesLen = len;
					} else if (type == 'HCDS') {
						raw = buf.data() + at, rawLen = len;
					}
					at += len;
				}
			}
			at = end;
		}
		if (!names && !raw) {
			return;
		}
		ClearSlots();
		auto* dh = RE::TESDataHandler::GetSingleton();
		int   made = 0;
		if (names && dh) {
			std::size_t i = 0;
			auto        rd = [&](void* a_out, std::size_t a_n) {
				if (i + a_n > namesLen) {
					return false;
				}
				std::memcpy(a_out, names + i, a_n);
				i += a_n;
				return true;
			};
			std::uint32_t n = 0;
			rd(&n, 4);
			for (std::uint32_t j = 0; j < n; ++j) {
				std::uint16_t slot = 0;
				std::uint8_t  tier = 0, len = 0;
				std::uint32_t local = 0;
				char          plugin[256] = {};
				if (!rd(&slot, 2) || !rd(&tier, 1) || !rd(&len, 1) || !rd(plugin, len) || !rd(&local, 4)) {
					break;
				}
				auto* base = len ? dh->LookupForm<RE::AlchemyItem>(local, std::string_view(plugin, len)) : nullptr;
				if (slot < EspIds::kDishSlots && base && Bind(slot, base, static_cast<hc::Tier>((std::min)(tier, std::uint8_t(3))))) {
					++made;
				}
			}
		} else if (raw) {
			// a save from before the names were kept: by its form IDs, as the load order is now (it's nearly always
			// the same); the co-save's own load puts anything moved right afterwards
			std::size_t i = 0;
			std::uint32_t n = 0;
			if (rawLen >= 4) {
				std::memcpy(&n, raw, 4);
				i = 4;
			}
			for (std::uint32_t j = 0; j < n && i + 7 <= rawLen; ++j) {
				std::uint16_t slot = 0;
				std::uint8_t  tier = 0;
				RE::FormID    id = 0;
				std::memcpy(&slot, raw + i, 2);
				std::memcpy(&tier, raw + i + 2, 1);
				std::memcpy(&id, raw + i + 3, 4);
				i += 7;
				auto* base = RE::TESForm::LookupByID<RE::AlchemyItem>(id);
				if (slot < EspIds::kDishSlots && base && base->IsFood() && Bind(slot, base, static_cast<hc::Tier>((std::min)(tier, std::uint8_t(3))))) {
					++made;
				}
			}
		}
		g_preloaded = true;
		spdlog::info("Before loading {}: made {} cooked dishes from its co-save, so effects from them come back", name, made);
	}
}
