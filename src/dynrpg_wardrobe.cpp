/*
 * This file is part of EasyRPG Player.
 *
 * EasyRPG Player is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * EasyRPG Player is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with EasyRPG Player. If not, see <http://www.gnu.org/licenses/>.
 */

// Port of DynWardrobe by Bernard J. Badger (Aubrey the Bard)
// Extended for EasyRPG with AnimType_battle layers, JSON/XML support,
// equipment-free layers, conditions, custom config paths, and runtime commands.

// Headers
#include "dynrpg_wardrobe.h"
#include "async_handler.h"
#include "bitmap.h"
#include "cache.h"
#include "filefinder.h"
#include "game_actor.h"
#include "game_battle.h"
#include "game_interpreter_shared.h"
#include "game_party.h"
#include "game_switches.h"
#include "game_variables.h"
#include "main_data.h"
#include "output.h"
#include "sprite_actor.h"
#include "string_view.h"
#include "utils.h"

#include <lcf/data.h>
#include <lcf/inireader.h>
#include <lcf/reader_util.h>

#ifdef HAVE_NLOHMANN_JSON
#  include <nlohmann/json.hpp>
#endif

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <tuple>

namespace {
	enum WardrobeCSVIndex {
		ITEM_CSV_INDEX = 1,
		EQUIP_SLOT_CSV_INDEX = 2,
		ITEM_ANIM2_CSV_INDEX = 4,
		DRAWING_LAYER_CSV_INDEX = 5,
		ACTOR_ANIM2_CSV_INDEX = 7,
		// Optional extended CSV columns
		RULE_ID_CSV_INDEX = 8,
		ACTOR_IDS_CSV_INDEX = 9,
		SWITCH_ID_CSV_INDEX = 10,
		VAR_ID_CSV_INDEX = 11,
		VAR_OP_CSV_INDEX = 12,
		VAR_VAL_CSV_INDEX = 13,
		STATE_ID_CSV_INDEX = 14,
		HP_MIN_CSV_INDEX = 15,
		HP_MAX_CSV_INDEX = 16,
		SP_MIN_CSV_INDEX = 17,
		SP_MAX_CSV_INDEX = 18,
		DEFENDING_CSV_INDEX = 19,
		ROW_CSV_INDEX = 20
	};

	std::string_view StripQuotes(std::string_view s) {
		s = Utils::TrimWhitespace(s);
		if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
			s = s.substr(1, s.size() - 2);
		}
		return s;
	}

	void StripUtf8Bom(std::string& s) {
		if (s.size() >= 3 && s[0] == '\xEF' && s[1] == '\xBB' && s[2] == '\xBF') {
			s.erase(0, 3);
		}
	}

	bool IsWildcardToken(std::string_view s) {
		s = StripQuotes(s);
		std::string lower = Utils::LowerCase(s);
		return lower == "*" || lower == "all" || lower == "any";
	}

	std::set<int> ParseIntSet(std::string_view data) {
		data = StripQuotes(data);
		std::set<int> result;
		if (data.empty() || IsWildcardToken(data)) {
			return result;
		}
		auto tokens = Utils::Tokenize(data, [](char32_t c) { return c == ';'; });
		for (const auto& token : tokens) {
			auto trimmed = Utils::TrimWhitespace(token);
			if (!trimmed.empty()) {
				result.insert(std::atoi(ToString(trimmed).c_str()));
			}
		}
		return result;
	}

	bool ParseActorAnim2Field(std::string_view data, std::set<int>& out_ids, bool& out_any) {
		out_ids.clear();
		out_any = false;
		data = StripQuotes(data);
		if (data.empty()) {
			return false;
		}
		if (IsWildcardToken(data)) {
			out_any = true;
			return true;
		}
		out_ids = ParseIntSet(data);
		if (out_ids.count(0)) {
			out_ids.erase(0);
			out_any = true;
		}
		return out_any || !out_ids.empty();
	}

	DynRpg::WardrobePlugin::EquipSlot ParseEquipSlot(std::string_view str, bool allow_empty_as_none = false) {
		std::string upper = Utils::UpperCase(StripQuotes(str));
		if (upper.empty()) {
			return allow_empty_as_none ? DynRpg::WardrobePlugin::NONE_SLOT : DynRpg::WardrobePlugin::INVALID_SLOT;
		}
		if (upper == "NONE" || upper == "ANY" || upper == "ALWAYS") {
			return DynRpg::WardrobePlugin::NONE_SLOT;
		}
		if (upper == "ACCESSORY") {
			return DynRpg::WardrobePlugin::ACCESSORY_SLOT;
		}
		if (upper == "ARMOR") {
			return DynRpg::WardrobePlugin::ARMOR_SLOT;
		}
		if (upper == "HELMET") {
			return DynRpg::WardrobePlugin::HELMET_SLOT;
		}
		if (upper == "WEAPON") {
			return DynRpg::WardrobePlugin::WEAPON_SLOT;
		}
		if (upper == "SHIELD") {
			return DynRpg::WardrobePlugin::SHIELD_SLOT;
		}
		return DynRpg::WardrobePlugin::INVALID_SLOT;
	}

	bool ParseBool(std::string_view str, bool default_val = true) {
		std::string lower = Utils::LowerCase(StripQuotes(str));
		if (lower.empty()) {
			return default_val;
		}
		return lower == "1" || lower == "true" || lower == "yes" || lower == "on";
	}

	int ParseTriBool(std::string_view str) {
		std::string lower = Utils::LowerCase(StripQuotes(str));
		if (lower.empty() || lower == "-1" || lower == "any" || lower == "ignore") {
			return -1;
		}
		if (lower == "1" || lower == "true" || lower == "yes") {
			return 1;
		}
		if (lower == "0" || lower == "false" || lower == "no") {
			return 0;
		}
		return -1;
	}

	int ParseRowCondition(std::string_view str) {
		std::string lower = Utils::LowerCase(StripQuotes(str));
		if (lower == "front" || lower == "0") {
			return 0;
		}
		if (lower == "back" || lower == "1") {
			return 1;
		}
		return -1;
	}

	int ParseVariableOp(std::string_view str) {
		std::string lower = Utils::LowerCase(StripQuotes(str));
		if (lower == "==" || lower == "=" || lower == "eq" || lower == "0") {
			return 0;
		}
		if (lower == ">=" || lower == "ge" || lower == "1") {
			return 1;
		}
		if (lower == "<=" || lower == "le" || lower == "2") {
			return 2;
		}
		if (lower == ">" || lower == "gt" || lower == "3") {
			return 3;
		}
		if (lower == "<" || lower == "lt" || lower == "4") {
			return 4;
		}
		if (lower == "!=" || lower == "<>" || lower == "ne" || lower == "5") {
			return 5;
		}
		return 0;
	}

	void ParseNegatableId(std::string_view str, int& out_id, bool& out_flag) {
		str = StripQuotes(str);
		if (str.empty()) {
			out_id = 0;
			return;
		}
		if (str.front() == '!') {
			out_flag = false;
			out_id = std::abs(std::atoi(ToString(str.substr(1)).c_str()));
		} else {
			int v = std::atoi(ToString(str).c_str());
			if (v < 0) {
				out_flag = false;
				out_id = -v;
			} else {
				out_flag = true;
				out_id = v;
			}
		}
	}

	int GetEquippedItemId(const Game_Actor& actor, DynRpg::WardrobePlugin::EquipSlot slot) {
		switch (slot) {
			case DynRpg::WardrobePlugin::ACCESSORY_SLOT:
				return actor.GetAccessoryId();
			case DynRpg::WardrobePlugin::ARMOR_SLOT:
				return actor.GetArmorId();
			case DynRpg::WardrobePlugin::HELMET_SLOT:
				return actor.GetHelmetId();
			case DynRpg::WardrobePlugin::WEAPON_SLOT:
				return actor.GetWeaponId();
			case DynRpg::WardrobePlugin::SHIELD_SLOT:
				return actor.GetShieldId();
			default:
				return 0;
		}
	}

	// Minimal self-contained XML parser for wardrobe config files
	struct XmlNode {
		std::string name;
		std::vector<std::pair<std::string, std::string>> attributes;
		std::vector<XmlNode> children;
		std::string text;
	};

	std::string DecodeXmlEntities(std::string_view str) {
		std::string out = ToString(str);
		out = Utils::ReplaceAll(out, "&lt;", "<");
		out = Utils::ReplaceAll(out, "&gt;", ">");
		out = Utils::ReplaceAll(out, "&quot;", "\"");
		out = Utils::ReplaceAll(out, "&apos;", "'");
		out = Utils::ReplaceAll(out, "&amp;", "&");
		return out;
	}

	void SkipXmlWhitespace(const std::string& src, size_t& pos) {
		while (pos < src.size() && std::isspace(static_cast<unsigned char>(src[pos]))) {
			++pos;
		}
	}

	bool ParseXmlNode(const std::string& src, size_t& pos, XmlNode& out) {
		SkipXmlWhitespace(src, pos);
		if (pos >= src.size() || src[pos] != '<') {
			return false;
		}
		++pos;
		if (pos >= src.size() || src[pos] == '/' || src[pos] == '?' || src[pos] == '!') {
			return false;
		}

		size_t name_start = pos;
		while (pos < src.size() && !std::isspace(static_cast<unsigned char>(src[pos])) && src[pos] != '>' && src[pos] != '/') {
			++pos;
		}
		out.name = Utils::LowerCase(std::string_view(src).substr(name_start, pos - name_start));

		while (pos < src.size()) {
			SkipXmlWhitespace(src, pos);
			if (pos >= src.size()) {
				return false;
			}
			if (src[pos] == '/' && pos + 1 < src.size() && src[pos + 1] == '>') {
				pos += 2;
				return true;
			}
			if (src[pos] == '>') {
				++pos;
				break;
			}

			size_t attr_start = pos;
			while (pos < src.size() && src[pos] != '=' && !std::isspace(static_cast<unsigned char>(src[pos])) && src[pos] != '>') {
				++pos;
			}
			std::string attr_name = Utils::LowerCase(std::string_view(src).substr(attr_start, pos - attr_start));
			SkipXmlWhitespace(src, pos);
			std::string attr_val;
			if (pos < src.size() && src[pos] == '=') {
				++pos;
				SkipXmlWhitespace(src, pos);
				if (pos < src.size() && (src[pos] == '"' || src[pos] == '\'')) {
					char quote = src[pos++];
					size_t val_start = pos;
					while (pos < src.size() && src[pos] != quote) {
						++pos;
					}
					attr_val = DecodeXmlEntities(std::string_view(src).substr(val_start, pos - val_start));
					if (pos < src.size()) {
						++pos;
					}
				}
			}
			if (!attr_name.empty()) {
				out.attributes.emplace_back(std::move(attr_name), std::move(attr_val));
			}
		}

		// Parse children and text until matching </name>
		while (pos < src.size()) {
			SkipXmlWhitespace(src, pos);
			if (pos >= src.size()) {
				break;
			}
			if (src.compare(pos, 4, "<!--") == 0) {
				size_t end_comment = src.find("-->", pos + 4);
				pos = (end_comment == std::string::npos) ? src.size() : end_comment + 3;
				continue;
			}
			if (src.compare(pos, 2, "</") == 0) {
				size_t close_end = src.find('>', pos + 2);
				pos = (close_end == std::string::npos) ? src.size() : close_end + 1;
				return true;
			}
			if (src[pos] == '<') {
				XmlNode child;
				if (ParseXmlNode(src, pos, child)) {
					out.children.push_back(std::move(child));
				} else {
					++pos;
				}
			} else {
				size_t text_start = pos;
				while (pos < src.size() && src[pos] != '<') {
					++pos;
				}
				out.text += DecodeXmlEntities(Utils::TrimWhitespace(std::string_view(src).substr(text_start, pos - text_start)));
			}
		}
		return true;
	}

	std::vector<XmlNode> ParseXmlDocument(std::string src) {
		StripUtf8Bom(src);
		std::vector<XmlNode> roots;
		size_t pos = 0;
		while (pos < src.size()) {
			SkipXmlWhitespace(src, pos);
			if (pos >= src.size()) {
				break;
			}
			if (src.compare(pos, 2, "<?") == 0) {
				size_t end_pi = src.find("?>", pos + 2);
				pos = (end_pi == std::string::npos) ? src.size() : end_pi + 2;
				continue;
			}
			if (src.compare(pos, 4, "<!--") == 0) {
				size_t end_c = src.find("-->", pos + 4);
				pos = (end_c == std::string::npos) ? src.size() : end_c + 3;
				continue;
			}
			if (src[pos] == '<') {
				XmlNode node;
				if (ParseXmlNode(src, pos, node)) {
					roots.push_back(std::move(node));
				} else {
					++pos;
				}
			} else {
				++pos;
			}
		}
		return roots;
	}
}

bool DynRpg::WardrobePlugin::Condition::Evaluate(const Game_Actor& actor) const {
	if (!actor_ids.empty() && !actor_ids.count(actor.GetId())) {
		return false;
	}
	if (switch_id > 0 && Main_Data::game_switches) {
		if (Main_Data::game_switches->Get(switch_id) != switch_value) {
			return false;
		}
	}
	if (variable_id > 0 && Main_Data::game_variables) {
		if (!Game_Interpreter_Shared::CheckOperator(
				Main_Data::game_variables->Get(variable_id),
				variable_value,
				variable_op)) {
			return false;
		}
	}
	if (state_id > 0) {
		if (actor.HasState(state_id) != has_state) {
			return false;
		}
	}
	if (hp_min > 0 || hp_max < 100) {
		const int max_hp = actor.GetMaxHp();
		const int hp_pct = max_hp > 0 ? (actor.GetHp() * 100 / max_hp) : 0;
		if (hp_pct < hp_min || hp_pct > hp_max) {
			return false;
		}
	}
	if (sp_min > 0 || sp_max < 100) {
		const int max_sp = actor.GetMaxSp();
		const int sp_pct = max_sp > 0 ? (actor.GetSp() * 100 / max_sp) : 0;
		if (sp_pct < sp_min || sp_pct > sp_max) {
			return false;
		}
	}
	if (defending != -1 && actor.IsDefending() != (defending != 0)) {
		return false;
	}
	if (row != -1 && static_cast<int>(actor.GetBattleRow()) != row) {
		return false;
	}
	return true;
}

bool DynRpg::WardrobePlugin::Associator::IsValid() const {
	if (equip_slot == INVALID_SLOT) {
		return false;
	}
	const int anim2_count = static_cast<int>(lcf::Data::battleranimations.size());
	if (item_anim2_id < 1 || item_anim2_id > anim2_count) {
		return false;
	}
	if (!any_actor_anim2) {
		if (actor_anim2_ids.empty()) {
			return false;
		}
		for (int id : actor_anim2_ids) {
			if (id < 1 || id > anim2_count) {
				return false;
			}
		}
	}
	if (equip_slot != NONE_SLOT) {
		if (item_ids.empty()) {
			return false;
		}
		const int item_count = static_cast<int>(lcf::Data::items.size());
		for (int id : item_ids) {
			if (id < 0 || id > item_count) {
				return false;
			}
		}
	}
	return true;
}

bool DynRpg::WardrobePlugin::Associator::MatchesActorAndEquip(const Game_Actor& actor, int base_anim2_id) const {
	if (!enabled) {
		return false;
	}
	if (!any_actor_anim2 && !actor_anim2_ids.count(base_anim2_id)) {
		return false;
	}
	if (equip_slot != NONE_SLOT) {
		const int equipped_id = GetEquippedItemId(actor, equip_slot);
		if (!item_ids.count(equipped_id)) {
			return false;
		}
	}
	return cond.Evaluate(actor);
}

bool DynRpg::WardrobePlugin::ActorSignature::operator==(const ActorSignature& rhs) const {
	return base_anim2_id == rhs.base_anim2_id &&
		equipped == rhs.equipped &&
		active_uids == rhs.active_uids;
}

DynRpg::WardrobePlugin::WardrobePlugin(Game_DynRpg& instance) :
	DynRpgPlugin(dll_name, instance) {
	if (auto is = FileFinder::Game() ? FileFinder::Game().OpenFile("DynRPG.ini") : Filesystem_Stream::InputStream()) {
		lcf::INIReader ini(is);
		default_config_file = ToString(ini.GetString(dll_name, "ConfigFile", ""));
		if (default_config_file.empty()) {
			default_config_file = ToString(ini.GetString(dll_name, "File", ""));
		}
	}
	active_config_file = default_config_file;
	LoadConfig(false);
}

DynRpg::WardrobePlugin::~WardrobePlugin() = default;

std::string DynRpg::WardrobePlugin::ResolveConfigPath(std::string_view path) const {
	auto fs = FileFinder::Game();
	if (!path.empty()) {
		std::string canonical = FileFinder::MakeCanonical(path, 1);
		if (fs) {
			std::string found = fs.FindFile(canonical);
			if (!found.empty()) {
				return found;
			}
			if (canonical.find('/') == std::string::npos) {
				found = fs.FindFile("DynPlugins", canonical);
				if (!found.empty()) {
					return found;
				}
				return FileFinder::MakePath("DynPlugins", canonical);
			}
		}
		return canonical;
	}

	if (fs) {
		for (std::string_view candidate : { "DynWardrobe.json", "DynWardrobe.xml", "DynWardrobe.csv" }) {
			std::string found = fs.FindFile("DynPlugins", candidate);
			if (!found.empty()) {
				return found;
			}
		}
	}
	return "DynPlugins/DynWardrobe.csv";
}

bool DynRpg::WardrobePlugin::LoadConfig(bool allow_async_yield) {
	if (config_loaded) {
		return true;
	}

	std::string target_path = ResolveConfigPath(active_config_file);
	auto [dir, file] = FileFinder::GetPathAndFilename(target_path);

	auto* request = AsyncHandler::RequestFile(dir.empty() ? "." : dir, file);
	request->SetImportantFile(true);

	if (!request->IsReady()) {
		config_load_pending = true;
		config_request = request->Bind([this, target_path](FileRequestResult*) {
			config_load_pending = false;
			config_loaded = true;
			wardrobe.clear();
			auto is = FileFinder::Game() ? FileFinder::Game().OpenInputStream(target_path) : Filesystem_Stream::InputStream();
			if (!is) {
				Output::Warning("DynWardrobe: Could not open {}", target_path);
			} else {
				ParseConfigStream(is, target_path);
			}
			if (in_battle) {
				UpdateActors(false);
			}
		});
		request->Start();
		return !allow_async_yield;
	}

	config_load_pending = false;
	config_loaded = true;
	wardrobe.clear();
	auto is = FileFinder::Game() ? FileFinder::Game().OpenInputStream(target_path) : Filesystem_Stream::InputStream();
	if (!is) {
		Output::Warning("DynWardrobe: Could not open {}", target_path);
	} else {
		ParseConfigStream(is, target_path);
	}
	return true;
}

void DynRpg::WardrobePlugin::ParseConfigStream(Filesystem_Stream::InputStream& is, std::string_view filename) {
	std::string lower = Utils::LowerCase(filename);
	if (EndsWith(lower, ".json")) {
		ParseJson(is);
	} else if (EndsWith(lower, ".xml")) {
		ParseXml(is);
	} else {
		ParseCsv(is);
	}
	SortRules();
}

void DynRpg::WardrobePlugin::SortRules() {
	std::stable_sort(wardrobe.begin(), wardrobe.end(), [](const Associator& a, const Associator& b) {
		return std::tie(a.drawing_layer, a.equip_slot, a.item_anim2_id, a.actor_anim2_ids, a.item_ids) <
			std::tie(b.drawing_layer, b.equip_slot, b.item_anim2_id, b.actor_anim2_ids, b.item_ids);
	});
}

void DynRpg::WardrobePlugin::UpsertRule(Associator assoc) {
	if (!assoc.IsValid()) {
		return;
	}

	auto it = wardrobe.end();
	if (!assoc.rule_id.empty()) {
		it = std::find_if(wardrobe.begin(), wardrobe.end(), [&](const Associator& existing) {
			return existing.rule_id == assoc.rule_id;
		});
	} else {
		it = std::find_if(wardrobe.begin(), wardrobe.end(), [&](const Associator& existing) {
			return existing.equip_slot == assoc.equip_slot &&
				existing.item_anim2_id == assoc.item_anim2_id &&
				existing.any_actor_anim2 == assoc.any_actor_anim2 &&
				existing.actor_anim2_ids == assoc.actor_anim2_ids &&
				existing.item_ids == assoc.item_ids;
		});
	}

	if (it != wardrobe.end()) {
		assoc.uid = it->uid;
		*it = std::move(assoc);
	} else {
		assoc.uid = next_uid++;
		wardrobe.push_back(std::move(assoc));
	}
	SortRules();
}

void DynRpg::WardrobePlugin::ParseCsv(Filesystem_Stream::InputStream& is) {
	std::string line;
	if (!Utils::ReadLine(is, line)) {
		return;
	}

	while (Utils::ReadLine(is, line)) {
		if (Utils::TrimWhitespace(line).empty()) {
			continue;
		}

		auto cols = Utils::Tokenize(line, [](char32_t c) { return c == ','; });
		if (cols.size() <= ACTOR_ANIM2_CSV_INDEX) {
			continue;
		}

		Associator assoc;
		assoc.item_ids = ParseIntSet(cols[ITEM_CSV_INDEX]);
		assoc.equip_slot = ParseEquipSlot(cols[EQUIP_SLOT_CSV_INDEX], false);
		assoc.item_anim2_id = std::atoi(ToString(Utils::TrimWhitespace(cols[ITEM_ANIM2_CSV_INDEX])).c_str());
		assoc.drawing_layer = std::atoi(ToString(Utils::TrimWhitespace(cols[DRAWING_LAYER_CSV_INDEX])).c_str());
		ParseActorAnim2Field(cols[ACTOR_ANIM2_CSV_INDEX], assoc.actor_anim2_ids, assoc.any_actor_anim2);

		if (cols.size() > RULE_ID_CSV_INDEX) {
			assoc.rule_id = ToString(StripQuotes(cols[RULE_ID_CSV_INDEX]));
		}
		if (cols.size() > ACTOR_IDS_CSV_INDEX) {
			assoc.cond.actor_ids = ParseIntSet(cols[ACTOR_IDS_CSV_INDEX]);
		}
		if (cols.size() > SWITCH_ID_CSV_INDEX) {
			ParseNegatableId(cols[SWITCH_ID_CSV_INDEX], assoc.cond.switch_id, assoc.cond.switch_value);
		}
		if (cols.size() > VAR_ID_CSV_INDEX) {
			assoc.cond.variable_id = std::atoi(ToString(Utils::TrimWhitespace(cols[VAR_ID_CSV_INDEX])).c_str());
		}
		if (cols.size() > VAR_OP_CSV_INDEX) {
			assoc.cond.variable_op = ParseVariableOp(cols[VAR_OP_CSV_INDEX]);
		}
		if (cols.size() > VAR_VAL_CSV_INDEX) {
			assoc.cond.variable_value = std::atoi(ToString(Utils::TrimWhitespace(cols[VAR_VAL_CSV_INDEX])).c_str());
		}
		if (cols.size() > STATE_ID_CSV_INDEX) {
			ParseNegatableId(cols[STATE_ID_CSV_INDEX], assoc.cond.state_id, assoc.cond.has_state);
		}
		if (cols.size() > HP_MIN_CSV_INDEX && !Utils::TrimWhitespace(cols[HP_MIN_CSV_INDEX]).empty()) {
			assoc.cond.hp_min = std::atoi(ToString(Utils::TrimWhitespace(cols[HP_MIN_CSV_INDEX])).c_str());
		}
		if (cols.size() > HP_MAX_CSV_INDEX && !Utils::TrimWhitespace(cols[HP_MAX_CSV_INDEX]).empty()) {
			assoc.cond.hp_max = std::atoi(ToString(Utils::TrimWhitespace(cols[HP_MAX_CSV_INDEX])).c_str());
		}
		if (cols.size() > SP_MIN_CSV_INDEX && !Utils::TrimWhitespace(cols[SP_MIN_CSV_INDEX]).empty()) {
			assoc.cond.sp_min = std::atoi(ToString(Utils::TrimWhitespace(cols[SP_MIN_CSV_INDEX])).c_str());
		}
		if (cols.size() > SP_MAX_CSV_INDEX && !Utils::TrimWhitespace(cols[SP_MAX_CSV_INDEX]).empty()) {
			assoc.cond.sp_max = std::atoi(ToString(Utils::TrimWhitespace(cols[SP_MAX_CSV_INDEX])).c_str());
		}
		if (cols.size() > DEFENDING_CSV_INDEX) {
			assoc.cond.defending = ParseTriBool(cols[DEFENDING_CSV_INDEX]);
		}
		if (cols.size() > ROW_CSV_INDEX) {
			assoc.cond.row = ParseRowCondition(cols[ROW_CSV_INDEX]);
		}

		if (assoc.IsValid()) {
			assoc.uid = next_uid++;
			wardrobe.push_back(std::move(assoc));
		}
	}
}

void DynRpg::WardrobePlugin::ParseJson(Filesystem_Stream::InputStream& is) {
#ifndef HAVE_NLOHMANN_JSON
	(void)is;
	Output::Warning("DynWardrobe: JSON support is not compiled in");
#else
	auto raw = Utils::ReadStream(is);
	std::string text(raw.begin(), raw.end());
	StripUtf8Bom(text);

	nlohmann::json root = nlohmann::json::parse(text, nullptr, false);
	if (root.is_discarded()) {
		Output::Warning("DynWardrobe: Invalid JSON config file");
		return;
	}

	const nlohmann::json* array_node = nullptr;
	if (root.is_array()) {
		array_node = &root;
	} else if (root.is_object()) {
		if (root.contains("layers") && root["layers"].is_array()) {
			array_node = &root["layers"];
		} else if (root.contains("wardrobe") && root["wardrobe"].is_array()) {
			array_node = &root["wardrobe"];
		}
	}

	if (!array_node) {
		Output::Warning("DynWardrobe: JSON root must be an array or contain a 'layers' array");
		return;
	}

	auto read_int_set = [](const nlohmann::json& val, std::set<int>& out, bool* out_any = nullptr) {
		out.clear();
		if (val.is_array()) {
			for (const auto& elem : val) {
				if (elem.is_number_integer()) {
					int v = elem.get<int>();
					if (out_any && v == 0) {
						*out_any = true;
					} else {
						out.insert(v);
					}
				} else if (elem.is_string()) {
					std::string s = elem.get<std::string>();
					if (out_any && IsWildcardToken(s)) {
						*out_any = true;
					} else {
						out.insert(std::atoi(s.c_str()));
					}
				}
			}
		} else if (val.is_number_integer()) {
			int v = val.get<int>();
			if (out_any && v == 0) {
				*out_any = true;
			} else {
				out.insert(v);
			}
		} else if (val.is_string()) {
			if (out_any) {
				ParseActorAnim2Field(val.get<std::string>(), out, *out_any);
			} else {
				out = ParseIntSet(val.get<std::string>());
			}
		}
	};

	auto read_conditions = [&](const nlohmann::json& obj, Condition& cond) {
		if (obj.contains("actor_ids")) {
			read_int_set(obj["actor_ids"], cond.actor_ids);
		}
		if (obj.contains("switch_id") && obj["switch_id"].is_number_integer()) {
			int sw = obj["switch_id"].get<int>();
			if (sw < 0) {
				cond.switch_id = -sw;
				cond.switch_value = false;
			} else {
				cond.switch_id = sw;
			}
		}
		if (obj.contains("switch_value") && obj["switch_value"].is_boolean()) {
			cond.switch_value = obj["switch_value"].get<bool>();
		}
		if (obj.contains("variable_id") && obj["variable_id"].is_number_integer()) {
			cond.variable_id = obj["variable_id"].get<int>();
		}
		if (obj.contains("variable_op")) {
			if (obj["variable_op"].is_string()) {
				cond.variable_op = ParseVariableOp(obj["variable_op"].get<std::string>());
			} else if (obj["variable_op"].is_number_integer()) {
				cond.variable_op = obj["variable_op"].get<int>();
			}
		}
		if (obj.contains("variable_value") && obj["variable_value"].is_number_integer()) {
			cond.variable_value = obj["variable_value"].get<int>();
		}
		if (obj.contains("state_id") && obj["state_id"].is_number_integer()) {
			int st = obj["state_id"].get<int>();
			if (st < 0) {
				cond.state_id = -st;
				cond.has_state = false;
			} else {
				cond.state_id = st;
			}
		}
		if (obj.contains("has_state") && obj["has_state"].is_boolean()) {
			cond.has_state = obj["has_state"].get<bool>();
		}
		if (obj.contains("hp_min") && obj["hp_min"].is_number_integer()) {
			cond.hp_min = obj["hp_min"].get<int>();
		}
		if (obj.contains("hp_max") && obj["hp_max"].is_number_integer()) {
			cond.hp_max = obj["hp_max"].get<int>();
		}
		if (obj.contains("sp_min") && obj["sp_min"].is_number_integer()) {
			cond.sp_min = obj["sp_min"].get<int>();
		}
		if (obj.contains("sp_max") && obj["sp_max"].is_number_integer()) {
			cond.sp_max = obj["sp_max"].get<int>();
		}
		if (obj.contains("defending")) {
			if (obj["defending"].is_boolean()) {
				cond.defending = obj["defending"].get<bool>() ? 1 : 0;
			} else if (obj["defending"].is_number_integer()) {
				cond.defending = obj["defending"].get<int>();
			}
		}
		if (obj.contains("row")) {
			if (obj["row"].is_string()) {
				cond.row = ParseRowCondition(obj["row"].get<std::string>());
			} else if (obj["row"].is_number_integer()) {
				cond.row = obj["row"].get<int>();
			}
		}
	};

	for (const auto& entry : *array_node) {
		if (!entry.is_object()) {
			continue;
		}

		Associator assoc;
		assoc.equip_slot = NONE_SLOT;
		assoc.any_actor_anim2 = false;

		if (entry.contains("id") && entry["id"].is_string()) {
			assoc.rule_id = entry["id"].get<std::string>();
		} else if (entry.contains("rule_id") && entry["rule_id"].is_string()) {
			assoc.rule_id = entry["rule_id"].get<std::string>();
		}
		if (entry.contains("enabled") && entry["enabled"].is_boolean()) {
			assoc.enabled = entry["enabled"].get<bool>();
		}
		if (entry.contains("item_ids")) {
			read_int_set(entry["item_ids"], assoc.item_ids);
		}
		if (entry.contains("equip_slot") && entry["equip_slot"].is_string()) {
			assoc.equip_slot = ParseEquipSlot(entry["equip_slot"].get<std::string>(), true);
		}
		if (entry.contains("item_anim2_id") && entry["item_anim2_id"].is_number_integer()) {
			assoc.item_anim2_id = entry["item_anim2_id"].get<int>();
		}
		if (entry.contains("drawing_layer") && entry["drawing_layer"].is_number_integer()) {
			assoc.drawing_layer = entry["drawing_layer"].get<int>();
		}
		if (entry.contains("actor_anim2_ids")) {
			read_int_set(entry["actor_anim2_ids"], assoc.actor_anim2_ids, &assoc.any_actor_anim2);
		} else {
			assoc.any_actor_anim2 = true;
		}

		read_conditions(entry, assoc.cond);
		if (entry.contains("conditions") && entry["conditions"].is_object()) {
			read_conditions(entry["conditions"], assoc.cond);
		}

		if (assoc.IsValid()) {
			assoc.uid = next_uid++;
			wardrobe.push_back(std::move(assoc));
		}
	}
#endif
}

void DynRpg::WardrobePlugin::ParseXml(Filesystem_Stream::InputStream& is) {
	auto raw = Utils::ReadStream(is);
	std::string text(raw.begin(), raw.end());
	auto roots = ParseXmlDocument(std::move(text));

	auto apply_field = [](std::string_view key, std::string_view val, Associator& assoc) {
		if (key == "id" || key == "rule_id") {
			assoc.rule_id = ToString(val);
		} else if (key == "enabled") {
			assoc.enabled = ParseBool(val, true);
		} else if (key == "item_ids") {
			assoc.item_ids = ParseIntSet(val);
		} else if (key == "equip_slot") {
			assoc.equip_slot = ParseEquipSlot(val, true);
		} else if (key == "item_anim2_id") {
			assoc.item_anim2_id = std::atoi(ToString(val).c_str());
		} else if (key == "drawing_layer") {
			assoc.drawing_layer = std::atoi(ToString(val).c_str());
		} else if (key == "actor_anim2_ids") {
			ParseActorAnim2Field(val, assoc.actor_anim2_ids, assoc.any_actor_anim2);
		} else if (key == "actor_ids") {
			assoc.cond.actor_ids = ParseIntSet(val);
		} else if (key == "switch_id") {
			ParseNegatableId(val, assoc.cond.switch_id, assoc.cond.switch_value);
		} else if (key == "switch_value") {
			assoc.cond.switch_value = ParseBool(val, true);
		} else if (key == "variable_id") {
			assoc.cond.variable_id = std::atoi(ToString(val).c_str());
		} else if (key == "variable_op") {
			assoc.cond.variable_op = ParseVariableOp(val);
		} else if (key == "variable_value") {
			assoc.cond.variable_value = std::atoi(ToString(val).c_str());
		} else if (key == "state_id") {
			ParseNegatableId(val, assoc.cond.state_id, assoc.cond.has_state);
		} else if (key == "has_state") {
			assoc.cond.has_state = ParseBool(val, true);
		} else if (key == "hp_min") {
			assoc.cond.hp_min = std::atoi(ToString(val).c_str());
		} else if (key == "hp_max") {
			assoc.cond.hp_max = std::atoi(ToString(val).c_str());
		} else if (key == "sp_min") {
			assoc.cond.sp_min = std::atoi(ToString(val).c_str());
		} else if (key == "sp_max") {
			assoc.cond.sp_max = std::atoi(ToString(val).c_str());
		} else if (key == "defending") {
			assoc.cond.defending = ParseTriBool(val);
		} else if (key == "row") {
			assoc.cond.row = ParseRowCondition(val);
		}
	};

	std::function<void(const XmlNode&)> process_node = [&](const XmlNode& node) {
		if (node.name == "layer" || node.name == "rule" || node.name == "entry" || node.name == "associator") {
			Associator assoc;
			assoc.equip_slot = NONE_SLOT;
			bool has_actor_anim2_field = false;

			for (const auto& attr : node.attributes) {
				if (attr.first == "actor_anim2_ids") {
					has_actor_anim2_field = true;
				}
				apply_field(attr.first, attr.second, assoc);
			}
			for (const auto& child : node.children) {
				if (child.name == "conditions") {
					for (const auto& cattr : child.attributes) {
						apply_field(cattr.first, cattr.second, assoc);
					}
					for (const auto& cchild : child.children) {
						apply_field(cchild.name, cchild.text, assoc);
					}
				} else {
					if (child.name == "actor_anim2_ids") {
						has_actor_anim2_field = true;
					}
					apply_field(child.name, child.text, assoc);
				}
			}

			if (!has_actor_anim2_field) {
				assoc.any_actor_anim2 = true;
			}

			if (assoc.IsValid()) {
				assoc.uid = next_uid++;
				wardrobe.push_back(std::move(assoc));
			}
			return;
		}

		for (const auto& child : node.children) {
			process_node(child);
		}
	};

	for (const auto& root : roots) {
		process_node(root);
	}
}

void DynRpg::WardrobePlugin::OnNewGame() {
	in_battle = false;
	actor_poses.clear();
	last_signatures.clear();
	asset_requests.clear();
	active_config_file = default_config_file;
	config_loaded = false;
	LoadConfig(false);
}

void DynRpg::WardrobePlugin::OnLoadGame() {
	in_battle = false;
	actor_poses.clear();
	last_signatures.clear();
	asset_requests.clear();
	active_config_file = default_config_file;
	config_loaded = false;
	LoadConfig(false);
}

DynRpg::WardrobePlugin::ActorSignature DynRpg::WardrobePlugin::ComputeActorSignature(const Game_Actor& actor) const {
	ActorSignature sig;
	sig.base_anim2_id = actor.GetBattleAnimationId();
	sig.equipped = {
		actor.GetWeaponId(),
		actor.GetShieldId(),
		actor.GetArmorId(),
		actor.GetHelmetId(),
		actor.GetAccessoryId()
	};

	for (const auto& assoc : wardrobe) {
		if (assoc.MatchesActorAndEquip(actor, sig.base_anim2_id)) {
			sig.active_uids.push_back(assoc.uid);
		}
	}
	return sig;
}

bool DynRpg::WardrobePlugin::HasActiveSignatureChanged() const {
	if (!Main_Data::game_party) {
		return false;
	}
	const auto actors = Main_Data::game_party->GetActors();
	if (actors.size() != last_signatures.size()) {
		return true;
	}
	for (const Game_Actor* actor : actors) {
		auto it = last_signatures.find(actor->GetId());
		if (it == last_signatures.end()) {
			return true;
		}
		if (ComputeActorSignature(*actor) != it->second) {
			return true;
		}
	}
	return false;
}

void DynRpg::WardrobePlugin::OnFrame(Scene::SceneType scene) {
	if (in_battle) {
		if (scene != Scene::Battle) {
			in_battle = false;
			actor_poses.clear();
			last_signatures.clear();
			asset_requests.clear();
		} else if (!config_load_pending && asset_requests.empty() && !wardrobe.empty()) {
			if (HasActiveSignatureChanged()) {
				UpdateActors(false);
			}
		}
	} else if (scene == Scene::Battle) {
		in_battle = true;
		UpdateActors(false);
	}
}

bool DynRpg::WardrobePlugin::HandleSetCommand(dyn_arg_list args) {
	if (args.size() < 5) {
		Output::Warning("dynwardrobe_set: Expected at least 5 arguments");
		return false;
	}

	Associator assoc;
	assoc.item_ids = ParseIntSet(args[0]);
	assoc.equip_slot = ParseEquipSlot(args[1], true);
	assoc.item_anim2_id = std::atoi(ToString(StripQuotes(args[2])).c_str());
	assoc.drawing_layer = std::atoi(ToString(StripQuotes(args[3])).c_str());
	ParseActorAnim2Field(args[4], assoc.actor_anim2_ids, assoc.any_actor_anim2);

	bool has_named_args = false;
	for (size_t i = 5; i < args.size(); ++i) {
		if (args[i].find('=') != std::string::npos) {
			has_named_args = true;
			break;
		}
	}

	if (has_named_args) {
		for (size_t i = 5; i < args.size(); ++i) {
			std::string_view token = StripQuotes(args[i]);
			auto eq_pos = token.find('=');
			if (eq_pos == std::string_view::npos) {
				continue;
			}
			std::string key = Utils::LowerCase(Utils::TrimWhitespace(token.substr(0, eq_pos)));
			std::string_view val = Utils::TrimWhitespace(token.substr(eq_pos + 1));

			if (key == "id" || key == "rule_id") {
				assoc.rule_id = ToString(val);
			} else if (key == "actors" || key == "actor_ids") {
				assoc.cond.actor_ids = ParseIntSet(val);
			} else if (key == "switch" || key == "switch_id") {
				ParseNegatableId(val, assoc.cond.switch_id, assoc.cond.switch_value);
			} else if (key == "switch_val" || key == "switch_value") {
				assoc.cond.switch_value = ParseBool(val, true);
			} else if (key == "var" || key == "var_id" || key == "variable_id") {
				assoc.cond.variable_id = std::atoi(ToString(val).c_str());
			} else if (key == "var_op" || key == "variable_op") {
				assoc.cond.variable_op = ParseVariableOp(val);
			} else if (key == "var_val" || key == "var_value" || key == "variable_value") {
				assoc.cond.variable_value = std::atoi(ToString(val).c_str());
			} else if (key == "state" || key == "state_id") {
				ParseNegatableId(val, assoc.cond.state_id, assoc.cond.has_state);
			} else if (key == "has_state") {
				assoc.cond.has_state = ParseBool(val, true);
			} else if (key == "hp_min") {
				assoc.cond.hp_min = std::atoi(ToString(val).c_str());
			} else if (key == "hp_max") {
				assoc.cond.hp_max = std::atoi(ToString(val).c_str());
			} else if (key == "sp_min") {
				assoc.cond.sp_min = std::atoi(ToString(val).c_str());
			} else if (key == "sp_max") {
				assoc.cond.sp_max = std::atoi(ToString(val).c_str());
			} else if (key == "defending") {
				assoc.cond.defending = ParseTriBool(val);
			} else if (key == "row") {
				assoc.cond.row = ParseRowCondition(val);
			} else if (key == "enabled") {
				assoc.enabled = ParseBool(val, true);
			}
		}
	} else {
		if (args.size() > 5) {
			assoc.rule_id = ToString(StripQuotes(args[5]));
		}
		if (args.size() > 6) {
			assoc.cond.actor_ids = ParseIntSet(args[6]);
		}
		if (args.size() > 7) {
			ParseNegatableId(args[7], assoc.cond.switch_id, assoc.cond.switch_value);
		}
		if (args.size() > 8) {
			assoc.cond.variable_id = std::atoi(ToString(StripQuotes(args[8])).c_str());
		}
		if (args.size() > 9) {
			assoc.cond.variable_op = ParseVariableOp(args[9]);
		}
		if (args.size() > 10) {
			assoc.cond.variable_value = std::atoi(ToString(StripQuotes(args[10])).c_str());
		}
		if (args.size() > 11) {
			ParseNegatableId(args[11], assoc.cond.state_id, assoc.cond.has_state);
		}
		if (args.size() > 12 && !Utils::TrimWhitespace(args[12]).empty()) {
			assoc.cond.hp_min = std::atoi(ToString(StripQuotes(args[12])).c_str());
		}
		if (args.size() > 13 && !Utils::TrimWhitespace(args[13]).empty()) {
			assoc.cond.hp_max = std::atoi(ToString(StripQuotes(args[13])).c_str());
		}
		if (args.size() > 14 && !Utils::TrimWhitespace(args[14]).empty()) {
			assoc.cond.sp_min = std::atoi(ToString(StripQuotes(args[14])).c_str());
		}
		if (args.size() > 15 && !Utils::TrimWhitespace(args[15]).empty()) {
			assoc.cond.sp_max = std::atoi(ToString(StripQuotes(args[15])).c_str());
		}
		if (args.size() > 16) {
			assoc.cond.defending = ParseTriBool(args[16]);
		}
		if (args.size() > 17) {
			assoc.cond.row = ParseRowCondition(args[17]);
		}
		if (args.size() > 18) {
			assoc.enabled = ParseBool(args[18], true);
		}
	}

	if (!assoc.IsValid()) {
		Output::Warning("dynwardrobe_set: Invalid wardrobe parameters");
		return false;
	}

	UpsertRule(std::move(assoc));
	return true;
}

bool DynRpg::WardrobePlugin::RemoveRules(dyn_arg_list args) {
	if (args.empty()) {
		return false;
	}

	size_t before = wardrobe.size();
	if (args.size() == 1) {
		std::string_view id = StripQuotes(args[0]);
		wardrobe.erase(std::remove_if(wardrobe.begin(), wardrobe.end(), [&](const Associator& a) {
			return !a.rule_id.empty() && a.rule_id == id;
		}), wardrobe.end());
	} else if (args.size() >= 4) {
		std::set<int> items = ParseIntSet(args[0]);
		EquipSlot slot = ParseEquipSlot(args[1], true);
		bool any_item_anim2 = IsWildcardToken(args[2]) || std::atoi(ToString(StripQuotes(args[2])).c_str()) == 0;
		int item_anim2 = std::atoi(ToString(StripQuotes(args[2])).c_str());
		std::set<int> actor_anim2;
		bool any_actor_anim2 = false;
		ParseActorAnim2Field(args[3], actor_anim2, any_actor_anim2);

		wardrobe.erase(std::remove_if(wardrobe.begin(), wardrobe.end(), [&](const Associator& a) {
			if (a.equip_slot != slot) {
				return false;
			}
			if (!any_item_anim2 && a.item_anim2_id != item_anim2) {
				return false;
			}
			if (!any_actor_anim2 && (a.any_actor_anim2 || a.actor_anim2_ids != actor_anim2)) {
				return false;
			}
			if (slot != NONE_SLOT && a.item_ids != items) {
				return false;
			}
			return true;
		}), wardrobe.end());
	}
	return wardrobe.size() != before;
}

bool DynRpg::WardrobePlugin::Invoke(std::string_view func, dyn_arg_list args, bool& do_yield, Game_Interpreter*) {
	if (func == "dynwardrobe_update") {
		do_yield = !UpdateActors(true);
		return true;
	}
	if (func == "dynwardrobe_set") {
		if (HandleSetCommand(args) && in_battle) {
			do_yield = !UpdateActors(true);
		}
		return true;
	}
	if (func == "dynwardrobe_remove") {
		if (RemoveRules(args) && in_battle) {
			do_yield = !UpdateActors(true);
		}
		return true;
	}
	if (func == "dynwardrobe_clear") {
		wardrobe.clear();
		if (in_battle) {
			UpdateActors(false);
			RefreshBattleSprites();
		}
		return true;
	}
	if (func == "dynwardrobe_load") {
		if (args.empty()) {
			Output::Warning("dynwardrobe_load: Missing config file path");
			return true;
		}
		active_config_file = ToString(StripQuotes(args[0]));
		config_loaded = false;
		if (!LoadConfig(true)) {
			do_yield = true;
			return true;
		}
		if (in_battle) {
			do_yield = !UpdateActors(true);
		}
		return true;
	}
	return false;
}

bool DynRpg::WardrobePlugin::UpdateActors(bool allow_async_yield) {
	if (!config_loaded) {
		if (!LoadConfig(allow_async_yield)) {
			return false;
		}
	}

	if (wardrobe.empty() || !Main_Data::game_party) {
		actor_poses.clear();
		last_signatures.clear();
		return true;
	}

	asset_requests.clear();
	std::vector<std::string> required_files;

	auto collect_anim2_files = [&](int anim2_id) {
		const auto* anim = lcf::ReaderUtil::GetElement(lcf::Data::battleranimations, anim2_id);
		if (!anim) {
			return;
		}
		for (int p = 0; p < num_actor_poses && p < static_cast<int>(anim->poses.size()); ++p) {
			const auto& pose = anim->poses[p];
			if (pose.animation_type != lcf::rpg::BattlerAnimationPose::AnimType_battle && !pose.battler_name.empty()) {
				required_files.push_back(ToString(pose.battler_name));
			}
		}
	};

	for (const Game_Actor* actor : Main_Data::game_party->GetActors()) {
		const int base_anim2_id = actor->GetBattleAnimationId();
		collect_anim2_files(base_anim2_id);

		for (const auto& assoc : wardrobe) {
			if (assoc.MatchesActorAndEquip(*actor, base_anim2_id)) {
				collect_anim2_files(assoc.item_anim2_id);
			}
		}
	}

	std::sort(required_files.begin(), required_files.end());
	required_files.erase(std::unique(required_files.begin(), required_files.end()), required_files.end());

	std::vector<FileRequestAsync*> pending_requests;
	for (const auto& name : required_files) {
		auto* req = AsyncHandler::RequestFile("BattleCharSet", name);
		req->SetGraphicFile(true);
		if (!req->IsReady()) {
			if (allow_async_yield) {
				req->SetImportantFile(true);
			}
			pending_requests.push_back(req);
		}
	}

	if (!pending_requests.empty()) {
		for (auto* req : pending_requests) {
			asset_requests.push_back(req->Bind([this](FileRequestResult*) {
				if (!AsyncHandler::IsGraphicFilePending()) {
					asset_requests.clear();
					BuildActorPoses();
					RefreshBattleSprites();
				}
			}));
			req->Start();
		}
		return false;
	}

	BuildActorPoses();
	RefreshBattleSprites();
	return true;
}

void DynRpg::WardrobePlugin::BuildActorPoses() {
	actor_poses.clear();
	last_signatures.clear();
	if (wardrobe.empty() || !Main_Data::game_party) {
		return;
	}

	for (const Game_Actor* actor : Main_Data::game_party->GetActors()) {
		last_signatures[actor->GetId()] = ComputeActorSignature(*actor);

		auto& poses = actor_poses[actor->GetId()];
		const int base_anim2_id = actor->GetBattleAnimationId();
		bool base_drawn = false;

		for (const auto& assoc : wardrobe) {
			if (!base_drawn && assoc.drawing_layer >= 0) {
				AppendAnim2Layers(base_anim2_id, true, poses);
				base_drawn = true;
			}

			if (assoc.MatchesActorAndEquip(*actor, base_anim2_id)) {
				AppendAnim2Layers(assoc.item_anim2_id, false, poses);
			}
		}

		if (!base_drawn) {
			AppendAnim2Layers(base_anim2_id, true, poses);
		}
	}
}

void DynRpg::WardrobePlugin::AppendAnim2Layers(int anim2_id, bool is_base, std::array<PoseLayerList, num_actor_poses>& dst_poses) {
	const auto* anim = lcf::ReaderUtil::GetElement(lcf::Data::battleranimations, anim2_id);
	if (!anim) {
		return;
	}

	std::string prev_name;
	BitmapRef src_bitmap;

	for (int p = 0; p < num_actor_poses && p < static_cast<int>(anim->poses.size()); ++p) {
		const auto& pose = anim->poses[p];
		auto& layers = dst_poses[p];

		if (pose.animation_type == lcf::rpg::BattlerAnimationPose::AnimType_battle) {
			if (is_base || pose.battle_animation_id > 0) {
				PoseLayer layer;
				layer.battle_animation_id = pose.battle_animation_id;
				layer.is_base = is_base;
				layers.push_back(std::move(layer));
			}
			continue;
		}

		if (pose.battler_name.empty()) {
			continue;
		}

		if (!src_bitmap || pose.battler_name != prev_name) {
			prev_name = ToString(pose.battler_name);
			src_bitmap = Cache::Battlecharset(prev_name);
		}

		if (src_bitmap) {
			if (layers.empty() || !layers.back().charset) {
				PoseLayer layer;
				layer.charset = Bitmap::Create(pose_width, pose_height, true);
				layer.charset->Clear();
				layers.push_back(std::move(layer));
			}

			Rect src_rect(0, pose.battler_index * pose_height, pose_width, pose_height);
			layers.back().charset->Blit(0, 0, *src_bitmap, src_rect, Opacity::Opaque());
		}
	}
}

void DynRpg::WardrobePlugin::RefreshBattleSprites() {
	if (!Game_Battle::IsBattleRunning() || !Main_Data::game_party) {
		return;
	}
	for (Game_Actor* actor : Main_Data::game_party->GetActors()) {
		if (auto* sprite = actor->GetActorBattleSprite()) {
			sprite->RefreshWardrobe();
		}
	}
}

const DynRpg::WardrobePlugin::PoseLayerList* DynRpg::WardrobePlugin::GetActorPoseLayers(int actor_id, int pose_index) const {
	if (pose_index < 0 || pose_index >= num_actor_poses) {
		return nullptr;
	}
	auto it = actor_poses.find(actor_id);
	if (it == actor_poses.end() || it->second[pose_index].empty()) {
		return nullptr;
	}
	return &it->second[pose_index];
}
