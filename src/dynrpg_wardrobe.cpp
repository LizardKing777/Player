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
// equipment-free layers, conditions, custom config paths, runtime commands,
// map CharSet layering (Player, Vehicles, Events), FaceSet layering,
// dynamic palette/tone tinting, .act palette file injection, high-res portrait autoscaling,
// and transform support (Angle, Offset, Scale).

// Headers
#include "dynrpg_wardrobe.h"
#include "async_handler.h"
#include "bitmap.h"
#include "cache.h"
#include "filefinder.h"
#include "game_actor.h"
#include "game_actors.h"
#include "game_battle.h"
#include "game_character.h"
#include "game_event.h"
#include "game_interpreter_shared.h"
#include "game_map.h"
#include "game_party.h"
#include "game_player.h"
#include "game_switches.h"
#include "game_variables.h"
#include "game_vehicle.h"
#include "main_data.h"
#include "output.h"
#include "scene.h"
#include "sprite_actor.h"
#include "sprite_character.h"
#include "string_view.h"
#include "utils.h"

#include <lcf/data.h>
#include <lcf/inireader.h>
#include <lcf/reader_util.h>

#ifdef HAVE_NLOHMANN_JSON
#	include <nlohmann/json.hpp>
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <tuple>

namespace {
	enum WardrobeCSVIndex {
		ITEM_CSV_INDEX = 1,
		EQUIP_SLOT_CSV_INDEX = 2,
		ITEM_ANIM2_CSV_INDEX = 4,
		DRAWING_LAYER_CSV_INDEX = 5,
		ACTOR_ANIM2_CSV_INDEX = 7,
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
		ROW_CSV_INDEX = 20,
		COLOR_CSV_INDEX = 21
	};

	enum CharsetCSVIndex {
		CS_TARGET_IDS_INDEX = 0,
		CS_BASE_CHARSETS_INDEX = 1,
		CS_EQUIP_SLOT_INDEX = 2,
		CS_ITEM_IDS_INDEX = 3,
		CS_LAYER_CHARSET_INDEX = 4,
		CS_LAYER_INDEX_INDEX = 5,
		CS_DRAWING_LAYERS_INDEX = 6,
		CS_FOLDER_INDEX = 7,
		CS_MAP_IDS_INDEX = 8,
		CS_RULE_ID_INDEX = 9,
		CS_ACTOR_IDS_INDEX = 10,
		CS_SWITCH_ID_INDEX = 11,
		CS_VAR_ID_INDEX = 12,
		CS_VAR_OP_INDEX = 13,
		CS_VAR_VAL_INDEX = 14,
		CS_STATE_ID_INDEX = 15,
		CS_HP_MIN_INDEX = 16,
		CS_HP_MAX_INDEX = 17,
		CS_SP_MIN_INDEX = 18,
		CS_SP_MAX_INDEX = 19,
		CS_COLOR_INDEX = 20
	};

	enum FaceCSVIndex {
		FC_BASE_FACES_INDEX = 0,
		FC_EQUIP_SLOT_INDEX = 1,
		FC_ITEM_IDS_INDEX = 2,
		FC_LAYER_FACESET_INDEX = 3,
		FC_LAYER_INDEX_INDEX = 4,
		FC_DRAWING_LAYER_INDEX = 5,
		FC_IGNORE_FLIP_INDEX = 6,
		FC_FOLDER_INDEX = 7,
		FC_CONTEXT_INDEX = 8,
		FC_RULE_ID_INDEX = 9,
		FC_ACTOR_IDS_INDEX = 10,
		FC_SWITCH_ID_INDEX = 11,
		FC_VAR_ID_INDEX = 12,
		FC_VAR_OP_INDEX = 13,
		FC_VAR_VAL_INDEX = 14,
		FC_STATE_ID_INDEX = 15,
		FC_HP_MIN_INDEX = 16,
		FC_HP_MAX_INDEX = 17,
		FC_SP_MIN_INDEX = 18,
		FC_SP_MAX_INDEX = 19,
		FC_COLOR_INDEX = 20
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

	bool ParseCharsetTargets(std::string_view data, std::set<int>& out_ids, bool& out_any, Game_DynRpg* dynrpg, Game_Interpreter* interp) {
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
		auto tokens = Utils::Tokenize(data, [](char32_t c) { return c == ';'; });
		for (const auto& token : tokens) {
			std::string lower = Utils::LowerCase(Utils::TrimWhitespace(token));
			if (lower.empty()) {
				continue;
			}
			if (lower == "player" || lower == "hero") {
				out_ids.insert(Game_Character::CharPlayer);
			} else if (lower == "boat") {
				out_ids.insert(Game_Character::CharBoat);
			} else if (lower == "ship") {
				out_ids.insert(Game_Character::CharShip);
			} else if (lower == "airship") {
				out_ids.insert(Game_Character::CharAirship);
			} else if (lower == "this" || lower == "thisevent") {
				if (dynrpg && interp) {
					int ev_id = dynrpg->GetEventId(*interp);
					if (ev_id > 0) {
						out_ids.insert(ev_id);
					}
				}
			} else {
				int id = std::atoi(lower.c_str());
				if (id == Game_Character::CharThisEvent && dynrpg && interp) {
					id = dynrpg->GetEventId(*interp);
				}
				if (id > 0) {
					out_ids.insert(id);
				}
			}
		}
		return out_any || !out_ids.empty();
	}

	std::vector<std::pair<std::string, int>> ParseBaseCharsets(std::string_view data) {
		std::vector<std::pair<std::string, int>> result;
		data = StripQuotes(data);
		if (data.empty() || IsWildcardToken(data)) {
			return result;
		}
		auto tokens = Utils::Tokenize(data, [](char32_t c) { return c == ';'; });
		for (const auto& token : tokens) {
			auto trimmed = Utils::TrimWhitespace(token);
			if (trimmed.empty()) {
				continue;
			}
			auto colon = trimmed.rfind(':');
			if (colon != std::string_view::npos) {
				std::string name = Utils::LowerCase(Utils::TrimWhitespace(trimmed.substr(0, colon)));
				int idx = std::atoi(ToString(Utils::TrimWhitespace(trimmed.substr(colon + 1))).c_str());
				result.emplace_back(std::move(name), idx);
			} else {
				result.emplace_back(Utils::LowerCase(trimmed), -1);
			}
		}
		return result;
	}

	void ParseDirectionLayers(std::string_view data, std::array<int, 4>& out_layers, std::array<bool, 4>& out_enabled) {
		data = StripQuotes(data);
		if (data.empty()) {
			return;
		}
		auto tokens = Utils::Tokenize(data, [](char32_t c) { return c == ';'; });
		if (tokens.size() == 1) {
			std::string lower = Utils::LowerCase(Utils::TrimWhitespace(tokens[0]));
			bool en = !(lower == "none" || lower == "skip" || lower == "off");
			int val = en ? std::atoi(lower.c_str()) : 0;
			out_layers.fill(val);
			out_enabled.fill(en);
			return;
		}
		for (size_t d = 0; d < 4 && d < tokens.size(); ++d) {
			std::string lower = Utils::LowerCase(Utils::TrimWhitespace(tokens[d]));
			if (lower == "none" || lower == "skip" || lower == "off") {
				out_enabled[d] = false;
				out_layers[d] = 0;
			} else {
				out_enabled[d] = true;
				out_layers[d] = std::atoi(lower.c_str());
			}
		}
	}

	std::string NormalizeCharsetFolder(std::string_view folder) {
		std::string lower = Utils::LowerCase(StripQuotes(folder));
		if (lower == "picture" || lower == "pictures") {
			return "Picture";
		}
		return "CharSet";
	}

	std::string NormalizeFaceFolder(std::string_view folder) {
		std::string lower = Utils::LowerCase(StripQuotes(folder));
		if (lower == "picture" || lower == "pictures") {
			return "Picture";
		}
		return "FaceSet";
	}

	DynRpg::WardrobePlugin::FaceContext ParseFaceContext(std::string_view str) {
		std::string upper = Utils::UpperCase(StripQuotes(str));
		if (upper == "ACTOR" || upper == "MENU") {
			return DynRpg::WardrobePlugin::FACE_CTX_ACTOR;
		}
		if (upper == "MESSAGE" || upper == "MSG") {
			return DynRpg::WardrobePlugin::FACE_CTX_MESSAGE;
		}
		if (upper == "SAVE" || upper == "LOAD" || upper == "FILE") {
			return DynRpg::WardrobePlugin::FACE_CTX_SAVE;
		}
		if (upper == "ALL" || upper == "EVERYWHERE") {
			return DynRpg::WardrobePlugin::FACE_CTX_ALL;
		}
		return DynRpg::WardrobePlugin::FACE_CTX_GAME;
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

	void ParseColorModToken(std::string_view key, std::string_view val, DynRpg::WardrobePlugin::ColorMod& color) {
		val = StripQuotes(val);
		if (key == "color" || key == "tint") {
			color.mode = DynRpg::WardrobePlugin::ColorMod::Multiply;
			if (!val.empty() && val.front() == '#' && val.size() == 7) {
				int hex = std::strtol(ToString(val.substr(1)).c_str(), nullptr, 16);
				color.r = (hex >> 16) & 0xFF;
				color.g = (hex >> 8) & 0xFF;
				color.b = hex & 0xFF;
			} else {
				auto rgb = Utils::Tokenize(val, [](char32_t c) { return c == ';' || c == ','; });
				if (rgb.size() >= 3) {
					color.r = std::atoi(ToString(rgb[0]).c_str());
					color.g = std::atoi(ToString(rgb[1]).c_str());
					color.b = std::atoi(ToString(rgb[2]).c_str());
				}
			}
		} else if (key == "tone") {
			color.mode = DynRpg::WardrobePlugin::ColorMod::Tone;
			auto t = Utils::Tokenize(val, [](char32_t c) { return c == ';' || c == ','; });
			if (t.size() >= 3) {
				color.r = std::atoi(ToString(t[0]).c_str());
				color.g = std::atoi(ToString(t[1]).c_str());
				color.b = std::atoi(ToString(t[2]).c_str());
				color.sat = (t.size() >= 4) ? std::atoi(ToString(t[3]).c_str()) : 100;
			}
		} else if (key == "color_vars" || key == "tone_vars") {
			color.mode = (key == "tone_vars") ? DynRpg::WardrobePlugin::ColorMod::Tone : DynRpg::WardrobePlugin::ColorMod::Multiply;
			auto v = Utils::Tokenize(val, [](char32_t c) { return c == ';' || c == ','; });
			if (v.size() >= 3) {
				color.var_r = std::atoi(ToString(v[0]).c_str());
				color.var_g = std::atoi(ToString(v[1]).c_str());
				color.var_b = std::atoi(ToString(v[2]).c_str());
			}
		} else if (key == "act" || key == "palette") {
			color.mode = DynRpg::WardrobePlugin::ColorMod::ActPaletteFile;
			color.act_filename = ToString(val);
		} else if (key == "angle" || key == "rot" || key == "rotation") {
			color.angle = std::atoi(ToString(val).c_str());
		} else if (key == "offset_x" || key == "x_offset" || key == "dx") {
			color.offset_x = std::atoi(ToString(val).c_str());
		} else if (key == "offset_y" || key == "y_offset" || key == "dy") {
			color.offset_y = std::atoi(ToString(val).c_str());
		} else if (key == "scale_x" || key == "x_scale" || key == "width_scale") {
			color.scale_x = std::atoi(ToString(val).c_str());
		} else if (key == "scale_y" || key == "y_scale" || key == "height_scale") {
			color.scale_y = std::atoi(ToString(val).c_str());
		} else if (key == "scale" || key == "zoom") {
			int sc = std::atoi(ToString(val).c_str());
			color.scale_x = sc;
			color.scale_y = sc;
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

	const Game_Actor* ResolveFaceConditionActor(const DynRpg::WardrobePlugin::Condition& cond, const Game_Actor* passed_actor) {
		if (passed_actor) {
			return passed_actor;
		}
		if (cond.actor_ids.size() == 1 && Main_Data::game_actors) {
			return Main_Data::game_actors->GetActor(*cond.actor_ids.begin());
		}
		if (Main_Data::game_party) {
			return Main_Data::game_party->GetActor(0);
		}
		return nullptr;
	}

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

	template <typename F>
	void ForEachMapCharacter(F&& fn) {
		if (Main_Data::game_player) {
			fn(*Main_Data::game_player);
		}
		for (auto vt : { Game_Vehicle::Boat, Game_Vehicle::Ship, Game_Vehicle::Airship }) {
			if (auto* vh = Game_Map::GetVehicle(vt); vh && vh->IsInCurrentMap()) {
				fn(*vh);
			}
		}
		for (auto& ev : Game_Map::GetEvents()) {
			fn(ev);
		}
	}
}

void DynRpg::WardrobePlugin::ColorMod::GetEffectiveRgb(int& out_r, int& out_g, int& out_b) const {
	out_r = (var_r > 0 && Main_Data::game_variables) ? Main_Data::game_variables->Get(var_r) : r;
	out_g = (var_g > 0 && Main_Data::game_variables) ? Main_Data::game_variables->Get(var_g) : g;
	out_b = (var_b > 0 && Main_Data::game_variables) ? Main_Data::game_variables->Get(var_b) : b;
}

BitmapRef DynRpg::WardrobePlugin::ApplyTransformAndColor(const Bitmap& src, const Rect& src_rect, const ColorMod& mod, bool has_key, uint8_t key_r, uint8_t key_g, uint8_t key_b, const ActPalette* act) {
	if (src_rect.width <= 0 || src_rect.height <= 0 || !src.pixels()) {
		return {};
	}

	int target_w = src_rect.width;
	int target_h = src_rect.height;

	if (mod.scale_x != 100 && mod.scale_x > 0) {
		target_w = std::max(1, (target_w * mod.scale_x) / 100);
	}
	if (mod.scale_y != 100 && mod.scale_y > 0) {
		target_h = std::max(1, (target_h * mod.scale_y) / 100);
	}

	BitmapRef out = Bitmap::Create(target_w, target_h, true);
	if (!out || !out->pixels()) {
		return {};
	}
	out->Clear();

	int tr, tg, tb;
	mod.GetEffectiveRgb(tr, tg, tb);

	const auto* src_bytes = reinterpret_cast<const uint8_t*>(src.pixels());
	auto* dst_bytes = reinterpret_cast<uint8_t*>(out->pixels());
	const int src_pitch = src.pitch();
	const int dst_pitch = out->pitch();

	double rad = (mod.angle % 360) * 3.14159265358979323846 / 180.0;
	double cos_a = std::cos(rad);
	double sin_a = std::sin(rad);
	double cx_src = src_rect.width / 2.0;
	double cy_src = src_rect.height / 2.0;
	double cx_dst = target_w / 2.0;
	double cy_dst = target_h / 2.0;

	for (int dy = 0; dy < target_h; ++dy) {
		uint8_t* dp = dst_bytes + (dy * dst_pitch);
		double yy = dy - cy_dst;

		for (int dx = 0; dx < target_w; ++dx) {
			double xx = dx - cx_dst;

			double sx = (cos_a * xx + sin_a * yy) + cx_src;
			double sy = (-sin_a * xx + cos_a * yy) + cy_src;

			int ix = static_cast<int>(std::round(sx));
			int iy = static_cast<int>(std::round(sy));

			if (ix < 0 || ix >= src_rect.width || iy < 0 || iy >= src_rect.height) {
				dp[0] = dp[1] = dp[2] = dp[3] = 0;
				dp += 4;
				continue;
			}

			const uint8_t* sp = src_bytes + (src_rect.y + iy) * src_pitch + ((src_rect.x + ix) * 4);
			uint8_t b = sp[0];
			uint8_t g = sp[1];
			uint8_t r = sp[2];
			uint8_t a = sp[3];

			if (a == 0 || (has_key && r == key_r && g == key_g && b == key_b)) {
				dp[0] = dp[1] = dp[2] = dp[3] = 0;
				dp += 4;
				continue;
			}

			if (mod.mode == ColorMod::ActPaletteFile && act && act->loaded) {
				uint8_t idx = static_cast<uint8_t>((r * 299 + g * 587 + b * 114) / 1000);
				if (idx == 0) {
					dp[0] = dp[1] = dp[2] = dp[3] = 0;
				} else {
					dp[0] = act->rgb[idx * 3 + 2];
					dp[1] = act->rgb[idx * 3 + 1];
					dp[2] = act->rgb[idx * 3 + 0];
					dp[3] = a;
				}
			} else if (mod.mode == ColorMod::Multiply) {
				dp[0] = static_cast<uint8_t>(std::clamp((b * tb) / 255, 0, 255));
				dp[1] = static_cast<uint8_t>(std::clamp((g * tg) / 255, 0, 255));
				dp[2] = static_cast<uint8_t>(std::clamp((r * tr) / 255, 0, 255));
				dp[3] = a;
			} else if (mod.mode == ColorMod::Tone) {
				int gray = (r * 299 + g * 587 + b * 114) / 1000;
				int r_sat = gray + ((r - gray) * mod.sat) / 100;
				int g_sat = gray + ((g - gray) * mod.sat) / 100;
				int b_sat = gray + ((b - gray) * mod.sat) / 100;

				dp[0] = static_cast<uint8_t>(std::clamp((b_sat * tb) / 100, 0, 255));
				dp[1] = static_cast<uint8_t>(std::clamp((g_sat * tg) / 100, 0, 255));
				dp[2] = static_cast<uint8_t>(std::clamp((r_sat * tr) / 100, 0, 255));
				dp[3] = a;
			} else {
				dp[0] = b;
				dp[1] = g;
				dp[2] = r;
				dp[3] = a;
			}

			dp += 4;
		}
	}

	return out;
}

const DynRpg::WardrobePlugin::ActPalette* DynRpg::WardrobePlugin::GetOrLoadActPalette(std::string_view filename) const {
	std::string clean_name = ToString(StripQuotes(filename));
	if (clean_name.empty()) {
		return nullptr;
	}

	auto it = act_cache.find(clean_name);
	if (it != act_cache.end()) {
		return it->second.loaded ? &it->second : nullptr;
	}

	ActPalette pal;
	std::string path = clean_name;
	if (!EndsWith(Utils::LowerCase(path), ".act")) {
		path += ".act";
	}

	auto fs = FileFinder::Game();
	Filesystem_Stream::InputStream is;
	if (fs) {
		is = fs.OpenInputStream(path);
		if (!is && path.find('/') == std::string::npos) {
			is = fs.OpenInputStream(FileFinder::MakePath("DynPlugins", path));
		}
		if (!is && path.find('/') == std::string::npos) {
			is = fs.OpenInputStream(FileFinder::MakePath("Picture", path));
		}
	}

	if (!is) {
		Output::Debug("DynWardrobe: Could not open palette file {}", path);
		act_cache[clean_name] = pal;
		return nullptr;
	}

	is.read(reinterpret_cast<char*>(pal.rgb.data()), 768);
	if (is.gcount() == 768) {
		pal.loaded = true;
	} else {
		Output::Warning("DynWardrobe: Palette file {} is corrupted (expected 768 bytes, got {})", path, static_cast<int>(is.gcount()));
	}

	auto res = act_cache.emplace(clean_name, pal);
	return res.first->second.loaded ? &res.first->second : nullptr;
}

bool DynRpg::WardrobePlugin::Condition::Evaluate(const Game_Actor* actor) const {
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

	const bool needs_actor = !actor_ids.empty() || state_id > 0 || hp_min > 0 || hp_max < 100 || sp_min > 0 || sp_max < 100 || defending != -1 || row != -1;
	if (!needs_actor) {
		return true;
	}
	if (!actor) {
		return false;
	}

	if (!actor_ids.empty() && !actor_ids.count(actor->GetId())) {
		return false;
	}
	if (state_id > 0 && actor->HasState(state_id) != has_state) {
		return false;
	}
	if (hp_min > 0 || hp_max < 100) {
		const int max_hp = actor->GetMaxHp();
		const int hp_pct = max_hp > 0 ? (actor->GetHp() * 100 / max_hp) : 0;
		if (hp_pct < hp_min || hp_pct > hp_max) {
			return false;
		}
	}
	if (sp_min > 0 || sp_max < 100) {
		const int max_sp = actor->GetMaxSp();
		const int sp_pct = max_sp > 0 ? (actor->GetSp() * 100 / max_sp) : 0;
		if (sp_pct < sp_min || sp_pct > sp_max) {
			return false;
		}
	}
	if (defending != -1 && actor->IsDefending() != (defending != 0)) {
		return false;
	}
	if (row != -1 && static_cast<int>(actor->GetBattleRow()) != row) {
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
	return cond.Evaluate(&actor);
}

bool DynRpg::WardrobePlugin::CharsetAssociator::IsValid() const {
	if (equip_slot == INVALID_SLOT || layer_charset.empty() || layer_index < 0) {
		return false;
	}
	if (!any_target && target_ids.empty() && base_charsets.empty()) {
		return false;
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

bool DynRpg::WardrobePlugin::CharsetAssociator::MatchesCharacter(const Game_Character& ch, int target_id, int map_id, const Game_Actor* lead_actor) const {
	if (!enabled) {
		return false;
	}
	if (!map_ids.empty() && !map_ids.count(map_id)) {
		return false;
	}
	if (!any_target && !target_ids.empty() && !target_ids.count(target_id)) {
		return false;
	}
	if (!base_charsets.empty()) {
		std::string ch_name = Utils::LowerCase(ch.GetSpriteName());
		int ch_idx = ch.GetSpriteIndex();
		bool matched = false;
		for (const auto& [name, idx] : base_charsets) {
			if (name == ch_name && (idx == -1 || idx == ch_idx)) {
				matched = true;
				break;
			}
		}
		if (!matched) {
			return false;
		}
	}
	if (equip_slot != NONE_SLOT) {
		if (!lead_actor || target_id != Game_Character::CharPlayer) {
			return false;
		}
		const int equipped_id = GetEquippedItemId(*lead_actor, equip_slot);
		if (!item_ids.count(equipped_id)) {
			return false;
		}
	}
	const Game_Actor* cond_actor = (target_id == Game_Character::CharPlayer) ? lead_actor : nullptr;
	return cond.Evaluate(cond_actor);
}

bool DynRpg::WardrobePlugin::FaceAssociator::IsValid() const {
	if (equip_slot == INVALID_SLOT || layer_faceset.empty() || layer_index < 0) {
		return false;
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

bool DynRpg::WardrobePlugin::FaceAssociator::MatchesFace(std::string_view face_name, int face_index, FaceContext active_ctx, const Game_Actor* actor) const {
	if (!enabled) {
		return false;
	}

	switch (context) {
		case FACE_CTX_GAME:
			if (active_ctx != FACE_CTX_ACTOR && active_ctx != FACE_CTX_MESSAGE) {
				return false;
			}
			break;
		case FACE_CTX_ACTOR:
			if (active_ctx != FACE_CTX_ACTOR) {
				return false;
			}
			break;
		case FACE_CTX_MESSAGE:
			if (active_ctx != FACE_CTX_MESSAGE) {
				return false;
			}
			break;
		case FACE_CTX_SAVE:
			if (active_ctx != FACE_CTX_SAVE) {
				return false;
			}
			break;
		case FACE_CTX_ALL:
			break;
	}

	if (!base_faces.empty()) {
		std::string lower_name = Utils::LowerCase(face_name);
		bool matched = false;
		for (const auto& [name, idx] : base_faces) {
			if (name == lower_name && (idx == -1 || idx == face_index)) {
				matched = true;
				break;
			}
		}
		if (!matched) {
			return false;
		}
	}

	const Game_Actor* eval_actor = (active_ctx == FACE_CTX_SAVE) ? nullptr : ResolveFaceConditionActor(cond, actor);

	if (equip_slot != NONE_SLOT) {
		if (!eval_actor) {
			return false;
		}
		const int equipped_id = GetEquippedItemId(*eval_actor, equip_slot);
		if (!item_ids.count(equipped_id)) {
			return false;
		}
	}

	return cond.Evaluate(eval_actor);
}

bool DynRpg::WardrobePlugin::ActorSignature::operator==(const ActorSignature& rhs) const {
	return base_anim2_id == rhs.base_anim2_id &&
		equipped == rhs.equipped &&
		active_uids == rhs.active_uids;
}

bool DynRpg::WardrobePlugin::CharsetSignature::operator==(const CharsetSignature& rhs) const {
	return map_id == rhs.map_id &&
		base_name == rhs.base_name &&
		base_index == rhs.base_index &&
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
		default_charset_config_file = ToString(ini.GetString(dll_name, "CharsetConfigFile", ""));
		if (default_charset_config_file.empty()) {
			default_charset_config_file = ToString(ini.GetString(dll_name, "CharsetFile", ""));
		}
		default_face_config_file = ToString(ini.GetString(dll_name, "FaceConfigFile", ""));
		if (default_face_config_file.empty()) {
			default_face_config_file = ToString(ini.GetString(dll_name, "FaceFile", ""));
		}
	}
	active_config_file = default_config_file;
	active_charset_config_file = default_charset_config_file;
	active_face_config_file = default_face_config_file;
	LoadConfig(false);

	auto has_default_file = [](std::initializer_list<std::string_view> candidates) {
		auto fs = FileFinder::Game();
		if (!fs) {
			return false;
		}
		for (auto name : candidates) {
			if (!fs.FindFile("DynPlugins", name).empty()) {
				return true;
			}
		}
		return false;
	};

	if (!default_charset_config_file.empty() || has_default_file({ "DynWardrobeCharset.json", "DynWardrobeCharset.xml", "DynWardrobeCharset.csv" })) {
		LoadCharsetConfig(false);
	} else {
		charset_config_loaded = true;
	}

	if (!default_face_config_file.empty() || has_default_file({ "DynWardrobeFace.json", "DynWardrobeFace.xml", "DynWardrobeFace.csv" })) {
		LoadFaceConfig(false);
	} else {
		face_config_loaded = true;
	}
}

DynRpg::WardrobePlugin::~WardrobePlugin() = default;

std::string DynRpg::WardrobePlugin::ResolveConfigPath(std::string_view path, ConfigKind kind) const {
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

	if (kind == ConfigKind::Charset) {
		if (fs) {
			for (std::string_view candidate : { "DynWardrobeCharset.json", "DynWardrobeCharset.xml", "DynWardrobeCharset.csv" }) {
				std::string found = fs.FindFile("DynPlugins", candidate);
				if (!found.empty()) {
					return found;
				}
			}
		}
		return "DynPlugins/DynWardrobeCharset.csv";
	}

	if (kind == ConfigKind::Face) {
		if (fs) {
			for (std::string_view candidate : { "DynWardrobeFace.json", "DynWardrobeFace.xml", "DynWardrobeFace.csv" }) {
				std::string found = fs.FindFile("DynPlugins", candidate);
				if (!found.empty()) {
					return found;
				}
			}
		}
		return "DynPlugins/DynWardrobeFace.csv";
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

	std::string target_path = ResolveConfigPath(active_config_file, ConfigKind::Main);
	auto [dir, file] = FileFinder::GetPathAndFilename(target_path);

	auto* request = AsyncHandler::RequestFile(dir.empty() ? "." : dir, file);
	request->SetImportantFile(true);

	if (!request->IsReady()) {
		config_load_pending = true;
		config_request = request->Bind([this, target_path](FileRequestResult*) {
			config_load_pending = false;
			config_loaded = true;
			wardrobe.clear();
			charset_wardrobe.clear();
			face_wardrobe.clear();
			auto is = FileFinder::Game() ? FileFinder::Game().OpenInputStream(target_path) : Filesystem_Stream::InputStream();
			if (!is) {
				Output::Debug("DynWardrobe: No config file found at {} (using defaults/comments)", target_path);
			} else {
				ParseConfigStream(is, target_path, ConfigKind::Main);
			}
			if (in_battle) {
				UpdateActors(false);
			} else if (!charset_wardrobe.empty()) {
				UpdateCharacters(false);
			}
		});
		request->Start();
		return !allow_async_yield;
	}

	config_load_pending = false;
	config_loaded = true;
	wardrobe.clear();
	charset_wardrobe.clear();
	face_wardrobe.clear();
	auto is = FileFinder::Game() ? FileFinder::Game().OpenInputStream(target_path) : Filesystem_Stream::InputStream();
	if (!is) {
		Output::Debug("DynWardrobe: No config file found at {} (using defaults/comments)", target_path);
	} else {
		ParseConfigStream(is, target_path, ConfigKind::Main);
	}
	return true;
}

bool DynRpg::WardrobePlugin::LoadCharsetConfig(bool allow_async_yield) {
	if (charset_config_loaded) {
		return true;
	}

	std::string target_path = ResolveConfigPath(active_charset_config_file, ConfigKind::Charset);
	auto [dir, file] = FileFinder::GetPathAndFilename(target_path);

	auto* request = AsyncHandler::RequestFile(dir.empty() ? "." : dir, file);
	request->SetImportantFile(true);

	if (!request->IsReady()) {
		charset_config_load_pending = true;
		charset_config_request = request->Bind([this, target_path](FileRequestResult*) {
			charset_config_load_pending = false;
			charset_config_loaded = true;
			charset_wardrobe.clear();
			auto is = FileFinder::Game() ? FileFinder::Game().OpenInputStream(target_path) : Filesystem_Stream::InputStream();
			if (!is) {
				Output::Debug("DynWardrobe: No config file found at {} (using defaults/comments)", target_path);
			} else {
				ParseConfigStream(is, target_path, ConfigKind::Charset);
			}
			UpdateCharacters(false);
		});
		request->Start();
		return !allow_async_yield;
	}

	charset_config_load_pending = false;
	charset_config_loaded = true;
	charset_wardrobe.clear();
	auto is = FileFinder::Game() ? FileFinder::Game().OpenInputStream(target_path) : Filesystem_Stream::InputStream();
	if (!is) {
		Output::Debug("DynWardrobe: No config file found at {} (using defaults/comments)", target_path);
	} else {
		ParseConfigStream(is, target_path, ConfigKind::Charset);
	}
	return true;
}

bool DynRpg::WardrobePlugin::LoadFaceConfig(bool allow_async_yield) {
	if (face_config_loaded) {
		return true;
	}

	std::string target_path = ResolveConfigPath(active_face_config_file, ConfigKind::Face);
	auto [dir, file] = FileFinder::GetPathAndFilename(target_path);

	auto* request = AsyncHandler::RequestFile(dir.empty() ? "." : dir, file);
	request->SetImportantFile(true);

	if (!request->IsReady()) {
		face_config_load_pending = true;
		face_config_request = request->Bind([this, target_path](FileRequestResult*) {
			face_config_load_pending = false;
			face_config_loaded = true;
			face_wardrobe.clear();
			auto is = FileFinder::Game() ? FileFinder::Game().OpenInputStream(target_path) : Filesystem_Stream::InputStream();
			if (!is) {
				Output::Debug("DynWardrobe: No config file found at {} (using defaults/comments)", target_path);
			} else {
				ParseConfigStream(is, target_path, ConfigKind::Face);
			}
		});
		request->Start();
		return !allow_async_yield;
	}

	face_config_load_pending = false;
	face_config_loaded = true;
	face_wardrobe.clear();
	auto is = FileFinder::Game() ? FileFinder::Game().OpenInputStream(target_path) : Filesystem_Stream::InputStream();
	if (!is) {
		Output::Debug("DynWardrobe: No config file found at {} (using defaults/comments)", target_path);
	} else {
		ParseConfigStream(is, target_path, ConfigKind::Face);
	}
	return true;
}

void DynRpg::WardrobePlugin::ParseConfigStream(Filesystem_Stream::InputStream& is, std::string_view filename, ConfigKind kind) {
	std::string lower = Utils::LowerCase(filename);
	if (EndsWith(lower, ".json")) {
		ParseJson(is, kind);
	} else if (EndsWith(lower, ".xml")) {
		ParseXml(is, kind);
	} else {
		if (kind == ConfigKind::Charset) {
			ParseCharsetCsv(is);
		} else if (kind == ConfigKind::Face) {
			ParseFaceCsv(is);
		} else {
			ParseBattleCsv(is);
		}
	}
	SortRules();
	SortCharsetRules();
	SortFaceRules();
}

void DynRpg::WardrobePlugin::SortRules() {
	std::stable_sort(wardrobe.begin(), wardrobe.end(), [](const Associator& a, const Associator& b) {
		return std::tie(a.drawing_layer, a.equip_slot, a.item_anim2_id, a.actor_anim2_ids, a.item_ids) <
			std::tie(b.drawing_layer, b.equip_slot, b.item_anim2_id, b.actor_anim2_ids, b.item_ids);
	});
}

void DynRpg::WardrobePlugin::SortCharsetRules() {
	std::stable_sort(charset_wardrobe.begin(), charset_wardrobe.end(), [](const CharsetAssociator& a, const CharsetAssociator& b) {
		return std::tie(a.equip_slot, a.layer_charset, a.layer_index, a.uid) <
			std::tie(b.equip_slot, b.layer_charset, b.layer_index, b.uid);
	});
}

void DynRpg::WardrobePlugin::SortFaceRules() {
	std::stable_sort(face_wardrobe.begin(), face_wardrobe.end(), [](const FaceAssociator& a, const FaceAssociator& b) {
		return std::tie(a.drawing_layer, a.equip_slot, a.layer_faceset, a.layer_index, a.uid) <
			std::tie(b.drawing_layer, b.equip_slot, b.layer_faceset, b.layer_index, b.uid);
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

void DynRpg::WardrobePlugin::UpsertCharsetRule(CharsetAssociator assoc) {
	if (!assoc.IsValid()) {
		return;
	}

	auto it = charset_wardrobe.end();
	if (!assoc.rule_id.empty()) {
		it = std::find_if(charset_wardrobe.begin(), charset_wardrobe.end(), [&](const CharsetAssociator& existing) {
			return existing.rule_id == assoc.rule_id;
		});
	} else {
		it = std::find_if(charset_wardrobe.begin(), charset_wardrobe.end(), [&](const CharsetAssociator& existing) {
			return existing.any_target == assoc.any_target &&
				existing.target_ids == assoc.target_ids &&
				existing.base_charsets == assoc.base_charsets &&
				existing.equip_slot == assoc.equip_slot &&
				existing.item_ids == assoc.item_ids &&
				Utils::StrICmp(existing.layer_charset, assoc.layer_charset) == 0 &&
				existing.layer_index == assoc.layer_index;
		});
	}

	if (it != charset_wardrobe.end()) {
		assoc.uid = it->uid;
		*it = std::move(assoc);
	} else {
		assoc.uid = next_uid++;
		charset_wardrobe.push_back(std::move(assoc));
	}
	SortCharsetRules();
}

void DynRpg::WardrobePlugin::UpsertFaceRule(FaceAssociator assoc) {
	if (!assoc.IsValid()) {
		return;
	}

	auto it = face_wardrobe.end();
	if (!assoc.rule_id.empty()) {
		it = std::find_if(face_wardrobe.begin(), face_wardrobe.end(), [&](const FaceAssociator& existing) {
			return existing.rule_id == assoc.rule_id;
		});
	} else {
		it = std::find_if(face_wardrobe.begin(), face_wardrobe.end(), [&](const FaceAssociator& existing) {
			return existing.context == assoc.context &&
				existing.base_faces == assoc.base_faces &&
				existing.equip_slot == assoc.equip_slot &&
				existing.item_ids == assoc.item_ids &&
				Utils::StrICmp(existing.layer_faceset, assoc.layer_faceset) == 0 &&
				existing.layer_index == assoc.layer_index;
		});
	}

	if (it != face_wardrobe.end()) {
		assoc.uid = it->uid;
		*it = std::move(assoc);
	} else {
		assoc.uid = next_uid++;
		face_wardrobe.push_back(std::move(assoc));
	}
	SortFaceRules();
}

void DynRpg::WardrobePlugin::ParseBattleCsv(Filesystem_Stream::InputStream& is) {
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
		if (cols.size() > COLOR_CSV_INDEX) {
			ParseColorModToken("color", cols[COLOR_CSV_INDEX], assoc.color);
		}

		if (assoc.IsValid()) {
			assoc.uid = next_uid++;
			wardrobe.push_back(std::move(assoc));
		}
	}
}

void DynRpg::WardrobePlugin::ParseCharsetCsv(Filesystem_Stream::InputStream& is) {
	std::string line;
	if (!Utils::ReadLine(is, line)) {
		return;
	}

	while (Utils::ReadLine(is, line)) {
		if (Utils::TrimWhitespace(line).empty()) {
			continue;
		}

		auto cols = Utils::Tokenize(line, [](char32_t c) { return c == ','; });
		if (cols.size() <= CS_DRAWING_LAYERS_INDEX) {
			continue;
		}

		CharsetAssociator assoc;
		ParseCharsetTargets(cols[CS_TARGET_IDS_INDEX], assoc.target_ids, assoc.any_target, nullptr, nullptr);
		assoc.base_charsets = ParseBaseCharsets(cols[CS_BASE_CHARSETS_INDEX]);
		assoc.equip_slot = ParseEquipSlot(cols[CS_EQUIP_SLOT_INDEX], true);
		assoc.item_ids = ParseIntSet(cols[CS_ITEM_IDS_INDEX]);
		assoc.layer_charset = ToString(StripQuotes(cols[CS_LAYER_CHARSET_INDEX]));
		assoc.layer_index = std::atoi(ToString(Utils::TrimWhitespace(cols[CS_LAYER_INDEX_INDEX])).c_str());
		ParseDirectionLayers(cols[CS_DRAWING_LAYERS_INDEX], assoc.drawing_layers, assoc.dir_enabled);

		if (cols.size() > CS_FOLDER_INDEX && !Utils::TrimWhitespace(cols[CS_FOLDER_INDEX]).empty()) {
			assoc.folder = NormalizeCharsetFolder(cols[CS_FOLDER_INDEX]);
		}
		if (cols.size() > CS_MAP_IDS_INDEX) {
			assoc.map_ids = ParseIntSet(cols[CS_MAP_IDS_INDEX]);
		}
		if (cols.size() > CS_RULE_ID_INDEX) {
			assoc.rule_id = ToString(StripQuotes(cols[CS_RULE_ID_INDEX]));
		}
		if (cols.size() > CS_ACTOR_IDS_INDEX) {
			assoc.cond.actor_ids = ParseIntSet(cols[CS_ACTOR_IDS_INDEX]);
		}
		if (cols.size() > CS_SWITCH_ID_INDEX) {
			ParseNegatableId(cols[CS_SWITCH_ID_INDEX], assoc.cond.switch_id, assoc.cond.switch_value);
		}
		if (cols.size() > CS_VAR_ID_INDEX) {
			assoc.cond.variable_id = std::atoi(ToString(Utils::TrimWhitespace(cols[CS_VAR_ID_INDEX])).c_str());
		}
		if (cols.size() > CS_VAR_OP_INDEX) {
			assoc.cond.variable_op = ParseVariableOp(cols[CS_VAR_OP_INDEX]);
		}
		if (cols.size() > CS_VAR_VAL_INDEX) {
			assoc.cond.variable_value = std::atoi(ToString(Utils::TrimWhitespace(cols[CS_VAR_VAL_INDEX])).c_str());
		}
		if (cols.size() > CS_STATE_ID_INDEX) {
			ParseNegatableId(cols[CS_STATE_ID_INDEX], assoc.cond.state_id, assoc.cond.has_state);
		}
		if (cols.size() > CS_HP_MIN_INDEX && !Utils::TrimWhitespace(cols[CS_HP_MIN_INDEX]).empty()) {
			assoc.cond.hp_min = std::atoi(ToString(Utils::TrimWhitespace(cols[CS_HP_MIN_INDEX])).c_str());
		}
		if (cols.size() > CS_HP_MAX_INDEX && !Utils::TrimWhitespace(cols[CS_HP_MAX_INDEX]).empty()) {
			assoc.cond.hp_max = std::atoi(ToString(Utils::TrimWhitespace(cols[CS_HP_MAX_INDEX])).c_str());
		}
		if (cols.size() > CS_SP_MIN_INDEX && !Utils::TrimWhitespace(cols[CS_SP_MIN_INDEX]).empty()) {
			assoc.cond.sp_min = std::atoi(ToString(Utils::TrimWhitespace(cols[CS_SP_MIN_INDEX])).c_str());
		}
		if (cols.size() > CS_SP_MAX_INDEX && !Utils::TrimWhitespace(cols[CS_SP_MAX_INDEX]).empty()) {
			assoc.cond.sp_max = std::atoi(ToString(Utils::TrimWhitespace(cols[CS_SP_MAX_INDEX])).c_str());
		}
		if (cols.size() > CS_COLOR_INDEX) {
			ParseColorModToken("color", cols[CS_COLOR_INDEX], assoc.color);
		}

		if (assoc.IsValid()) {
			assoc.uid = next_uid++;
			charset_wardrobe.push_back(std::move(assoc));
		}
	}
}

void DynRpg::WardrobePlugin::ParseFaceCsv(Filesystem_Stream::InputStream& is) {
	std::string line;
	if (!Utils::ReadLine(is, line)) {
		return;
	}

	while (Utils::ReadLine(is, line)) {
		if (Utils::TrimWhitespace(line).empty()) {
			continue;
		}

		auto cols = Utils::Tokenize(line, [](char32_t c) { return c == ','; });
		if (cols.size() <= FC_DRAWING_LAYER_INDEX) {
			continue;
		}

		FaceAssociator assoc;
		assoc.base_faces = ParseBaseCharsets(cols[FC_BASE_FACES_INDEX]);
		assoc.equip_slot = ParseEquipSlot(cols[FC_EQUIP_SLOT_INDEX], true);
		assoc.item_ids = ParseIntSet(cols[FC_ITEM_IDS_INDEX]);
		assoc.layer_faceset = ToString(StripQuotes(cols[FC_LAYER_FACESET_INDEX]));
		assoc.layer_index = std::atoi(ToString(Utils::TrimWhitespace(cols[FC_LAYER_INDEX_INDEX])).c_str());
		assoc.drawing_layer = std::atoi(ToString(Utils::TrimWhitespace(cols[FC_DRAWING_LAYER_INDEX])).c_str());

		if (cols.size() > FC_IGNORE_FLIP_INDEX) {
			assoc.ignore_flip = ParseBool(cols[FC_IGNORE_FLIP_INDEX], false);
		}
		if (cols.size() > FC_FOLDER_INDEX && !Utils::TrimWhitespace(cols[FC_FOLDER_INDEX]).empty()) {
			assoc.folder = NormalizeFaceFolder(cols[FC_FOLDER_INDEX]);
		}
		if (cols.size() > FC_CONTEXT_INDEX) {
			assoc.context = ParseFaceContext(cols[FC_CONTEXT_INDEX]);
		}
		if (cols.size() > FC_RULE_ID_INDEX) {
			assoc.rule_id = ToString(StripQuotes(cols[FC_RULE_ID_INDEX]));
		}
		if (cols.size() > FC_ACTOR_IDS_INDEX) {
			assoc.cond.actor_ids = ParseIntSet(cols[FC_ACTOR_IDS_INDEX]);
		}
		if (cols.size() > FC_SWITCH_ID_INDEX) {
			ParseNegatableId(cols[FC_SWITCH_ID_INDEX], assoc.cond.switch_id, assoc.cond.switch_value);
		}
		if (cols.size() > FC_VAR_ID_INDEX) {
			assoc.cond.variable_id = std::atoi(ToString(Utils::TrimWhitespace(cols[FC_VAR_ID_INDEX])).c_str());
		}
		if (cols.size() > FC_VAR_OP_INDEX) {
			assoc.cond.variable_op = ParseVariableOp(cols[FC_VAR_OP_INDEX]);
		}
		if (cols.size() > FC_VAR_VAL_INDEX) {
			assoc.cond.variable_value = std::atoi(ToString(Utils::TrimWhitespace(cols[FC_VAR_VAL_INDEX])).c_str());
		}
		if (cols.size() > FC_STATE_ID_INDEX) {
			ParseNegatableId(cols[FC_STATE_ID_INDEX], assoc.cond.state_id, assoc.cond.has_state);
		}
		if (cols.size() > FC_HP_MIN_INDEX && !Utils::TrimWhitespace(cols[FC_HP_MIN_INDEX]).empty()) {
			assoc.cond.hp_min = std::atoi(ToString(Utils::TrimWhitespace(cols[FC_HP_MIN_INDEX])).c_str());
		}
		if (cols.size() > FC_HP_MAX_INDEX && !Utils::TrimWhitespace(cols[FC_HP_MAX_INDEX]).empty()) {
			assoc.cond.hp_max = std::atoi(ToString(Utils::TrimWhitespace(cols[FC_HP_MAX_INDEX])).c_str());
		}
		if (cols.size() > FC_SP_MIN_INDEX && !Utils::TrimWhitespace(cols[FC_SP_MIN_INDEX]).empty()) {
			assoc.cond.sp_min = std::atoi(ToString(Utils::TrimWhitespace(cols[FC_SP_MIN_INDEX])).c_str());
		}
		if (cols.size() > FC_SP_MAX_INDEX && !Utils::TrimWhitespace(cols[FC_SP_MAX_INDEX]).empty()) {
			assoc.cond.sp_max = std::atoi(ToString(Utils::TrimWhitespace(cols[FC_SP_MAX_INDEX])).c_str());
		}
		if (cols.size() > FC_COLOR_INDEX) {
			ParseColorModToken("color", cols[FC_COLOR_INDEX], assoc.color);
		}

		if (assoc.IsValid()) {
			assoc.uid = next_uid++;
			face_wardrobe.push_back(std::move(assoc));
		}
	}
}

void DynRpg::WardrobePlugin::ParseJson(Filesystem_Stream::InputStream& is, ConfigKind kind) {
#ifndef HAVE_NLOHMANN_JSON
	(void)is;
	(void)kind;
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

	auto read_name_index_list = [](const nlohmann::json& val, std::vector<std::pair<std::string, int>>& out) {
		if (val.is_array()) {
			for (const auto& elem : val) {
				if (elem.is_string()) {
					auto parsed = ParseBaseCharsets(elem.get<std::string>());
					out.insert(out.end(), parsed.begin(), parsed.end());
				} else if (elem.is_object() && elem.contains("name") && elem["name"].is_string()) {
					int idx = elem.contains("index") && elem["index"].is_number_integer() ? elem["index"].get<int>() : -1;
					out.emplace_back(Utils::LowerCase(elem["name"].get<std::string>()), idx);
				}
			}
		} else if (val.is_string()) {
			out = ParseBaseCharsets(val.get<std::string>());
		}
	};

	auto read_color_mod = [&](const nlohmann::json& obj, ColorMod& color) {
		if (obj.contains("color") && obj["color"].is_string()) {
			ParseColorModToken("color", obj["color"].get<std::string>(), color);
		} else if (obj.contains("tint") && obj["tint"].is_string()) {
			ParseColorModToken("tint", obj["tint"].get<std::string>(), color);
		} else if (obj.contains("tone") && obj["tone"].is_string()) {
			ParseColorModToken("tone", obj["tone"].get<std::string>(), color);
		}
		if (obj.contains("act") && obj["act"].is_string()) {
			color.mode = ColorMod::ActPaletteFile;
			color.act_filename = obj["act"].get<std::string>();
		} else if (obj.contains("palette") && obj["palette"].is_string()) {
			color.mode = ColorMod::ActPaletteFile;
			color.act_filename = obj["palette"].get<std::string>();
		}
		if (obj.contains("color_vars") && obj["color_vars"].is_string()) {
			ParseColorModToken("color_vars", obj["color_vars"].get<std::string>(), color);
		}
		if (obj.contains("angle") && obj["angle"].is_number_integer()) {
			color.angle = obj["angle"].get<int>();
		}
		if (obj.contains("offset_x") && obj["offset_x"].is_number_integer()) {
			color.offset_x = obj["offset_x"].get<int>();
		}
		if (obj.contains("offset_y") && obj["offset_y"].is_number_integer()) {
			color.offset_y = obj["offset_y"].get<int>();
		}
		if (obj.contains("scale_x") && obj["scale_x"].is_number_integer()) {
			color.scale_x = obj["scale_x"].get<int>();
		}
		if (obj.contains("scale_y") && obj["scale_y"].is_number_integer()) {
			color.scale_y = obj["scale_y"].get<int>();
		}
		if (obj.contains("scale") && obj["scale"].is_number_integer()) {
			int sc = obj["scale"].get<int>();
			color.scale_x = sc;
			color.scale_y = sc;
		}
		if (obj.contains("r") && obj["r"].is_number_integer()) {
			color.r = obj["r"].get<int>();
		}
		if (obj.contains("g") && obj["g"].is_number_integer()) {
			color.g = obj["g"].get<int>();
		}
		if (obj.contains("b") && obj["b"].is_number_integer()) {
			color.b = obj["b"].get<int>();
		}
		if (obj.contains("sat") && obj["sat"].is_number_integer()) {
			color.sat = obj["sat"].get<int>();
		}
		if (obj.contains("var_r") && obj["var_r"].is_number_integer()) {
			color.var_r = obj["var_r"].get<int>();
		}
		if (obj.contains("var_g") && obj["var_g"].is_number_integer()) {
			color.var_g = obj["var_g"].get<int>();
		}
		if (obj.contains("var_b") && obj["var_b"].is_number_integer()) {
			color.var_b = obj["var_b"].get<int>();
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

	auto parse_battle_array = [&](const nlohmann::json& arr) {
		for (const auto& entry : arr) {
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

			read_color_mod(entry, assoc.color);
			read_conditions(entry, assoc.cond);
			if (entry.contains("conditions") && entry["conditions"].is_object()) {
				read_conditions(entry["conditions"], assoc.cond);
			}

			if (assoc.IsValid()) {
				assoc.uid = next_uid++;
				wardrobe.push_back(std::move(assoc));
			}
		}
	};

	auto parse_charset_array = [&](const nlohmann::json& arr) {
		for (const auto& entry : arr) {
			if (!entry.is_object()) {
				continue;
			}
			CharsetAssociator assoc;
			if (entry.contains("id") && entry["id"].is_string()) {
				assoc.rule_id = entry["id"].get<std::string>();
			} else if (entry.contains("rule_id") && entry["rule_id"].is_string()) {
				assoc.rule_id = entry["rule_id"].get<std::string>();
			}
			if (entry.contains("enabled") && entry["enabled"].is_boolean()) {
				assoc.enabled = entry["enabled"].get<bool>();
			}
			if (entry.contains("target_ids")) {
				const auto& t = entry["target_ids"];
				if (t.is_array()) {
					for (const auto& elem : t) {
						if (elem.is_number_integer()) {
							assoc.target_ids.insert(elem.get<int>());
						} else if (elem.is_string()) {
							std::set<int> tmp;
							bool tmp_any = false;
							ParseCharsetTargets(elem.get<std::string>(), tmp, tmp_any, nullptr, nullptr);
							assoc.any_target |= tmp_any;
							assoc.target_ids.insert(tmp.begin(), tmp.end());
						}
					}
				} else if (t.is_number_integer()) {
					assoc.target_ids.insert(t.get<int>());
				} else if (t.is_string()) {
					ParseCharsetTargets(t.get<std::string>(), assoc.target_ids, assoc.any_target, nullptr, nullptr);
				}
			}
			if (entry.contains("map_ids")) {
				read_int_set(entry["map_ids"], assoc.map_ids);
			}
			if (entry.contains("base_charsets")) {
				read_name_index_list(entry["base_charsets"], assoc.base_charsets);
			}
			if (entry.contains("equip_slot") && entry["equip_slot"].is_string()) {
				assoc.equip_slot = ParseEquipSlot(entry["equip_slot"].get<std::string>(), true);
			}
			if (entry.contains("item_ids")) {
				read_int_set(entry["item_ids"], assoc.item_ids);
			}
			if (entry.contains("layer_charset") && entry["layer_charset"].is_string()) {
				assoc.layer_charset = entry["layer_charset"].get<std::string>();
			}
			if (entry.contains("layer_index") && entry["layer_index"].is_number_integer()) {
				assoc.layer_index = entry["layer_index"].get<int>();
			}
			if (entry.contains("folder") && entry["folder"].is_string()) {
				assoc.folder = NormalizeCharsetFolder(entry["folder"].get<std::string>());
			}
			if (entry.contains("drawing_layer") && entry["drawing_layer"].is_number_integer()) {
				assoc.drawing_layers.fill(entry["drawing_layer"].get<int>());
			}
			if (entry.contains("drawing_layers")) {
				const auto& dl = entry["drawing_layers"];
				if (dl.is_array()) {
					for (size_t d = 0; d < 4 && d < dl.size(); ++d) {
						if (dl[d].is_number_integer()) {
							assoc.drawing_layers[d] = dl[d].get<int>();
							assoc.dir_enabled[d] = true;
						} else if (dl[d].is_string()) {
							std::string s = Utils::LowerCase(dl[d].get<std::string>());
							if (s == "none" || s == "skip" || s == "off") {
								assoc.dir_enabled[d] = false;
							} else {
								assoc.drawing_layers[d] = std::atoi(s.c_str());
								assoc.dir_enabled[d] = true;
							}
						}
					}
				} else if (dl.is_object()) {
					static constexpr const char* dirs[4] = { "up", "right", "down", "left" };
					for (size_t d = 0; d < 4; ++d) {
						if (dl.contains(dirs[d])) {
							if (dl[dirs[d]].is_number_integer()) {
								assoc.drawing_layers[d] = dl[dirs[d]].get<int>();
							} else if (dl[dirs[d]].is_boolean() && !dl[dirs[d]].get<bool>()) {
								assoc.dir_enabled[d] = false;
							}
						}
					}
				} else if (dl.is_string()) {
					ParseDirectionLayers(dl.get<std::string>(), assoc.drawing_layers, assoc.dir_enabled);
				}
			}

			read_color_mod(entry, assoc.color);
			read_conditions(entry, assoc.cond);
			if (entry.contains("conditions") && entry["conditions"].is_object()) {
				read_conditions(entry["conditions"], assoc.cond);
			}

			if (assoc.IsValid()) {
				assoc.uid = next_uid++;
				charset_wardrobe.push_back(std::move(assoc));
			}
		}
	};

	auto parse_face_array = [&](const nlohmann::json& arr) {
		for (const auto& entry : arr) {
			if (!entry.is_object()) {
				continue;
			}
			FaceAssociator assoc;
			if (entry.contains("id") && entry["id"].is_string()) {
				assoc.rule_id = entry["id"].get<std::string>();
			} else if (entry.contains("rule_id") && entry["rule_id"].is_string()) {
				assoc.rule_id = entry["rule_id"].get<std::string>();
			}
			if (entry.contains("enabled") && entry["enabled"].is_boolean()) {
				assoc.enabled = entry["enabled"].get<bool>();
			}
			if (entry.contains("context") && entry["context"].is_string()) {
				assoc.context = ParseFaceContext(entry["context"].get<std::string>());
			} else if (entry.contains("ctx") && entry["ctx"].is_string()) {
				assoc.context = ParseFaceContext(entry["ctx"].get<std::string>());
			}
			if (entry.contains("base_faces")) {
				read_name_index_list(entry["base_faces"], assoc.base_faces);
			}
			if (entry.contains("equip_slot") && entry["equip_slot"].is_string()) {
				assoc.equip_slot = ParseEquipSlot(entry["equip_slot"].get<std::string>(), true);
			}
			if (entry.contains("item_ids")) {
				read_int_set(entry["item_ids"], assoc.item_ids);
			}
			if (entry.contains("layer_faceset") && entry["layer_faceset"].is_string()) {
				assoc.layer_faceset = entry["layer_faceset"].get<std::string>();
			} else if (entry.contains("layer_face") && entry["layer_face"].is_string()) {
				assoc.layer_faceset = entry["layer_face"].get<std::string>();
			}
			if (entry.contains("layer_index") && entry["layer_index"].is_number_integer()) {
				assoc.layer_index = entry["layer_index"].get<int>();
			}
			if (entry.contains("folder") && entry["folder"].is_string()) {
				assoc.folder = NormalizeFaceFolder(entry["folder"].get<std::string>());
			}
			if (entry.contains("drawing_layer") && entry["drawing_layer"].is_number_integer()) {
				assoc.drawing_layer = entry["drawing_layer"].get<int>();
			}
			if (entry.contains("ignore_flip") && entry["ignore_flip"].is_boolean()) {
				assoc.ignore_flip = entry["ignore_flip"].get<bool>();
			} else if (entry.contains("no_flip") && entry["no_flip"].is_boolean()) {
				assoc.ignore_flip = entry["no_flip"].get<bool>();
			}

			read_color_mod(entry, assoc.color);
			read_conditions(entry, assoc.cond);
			if (entry.contains("conditions") && entry["conditions"].is_object()) {
				read_conditions(entry["conditions"], assoc.cond);
			}

			if (assoc.IsValid()) {
				assoc.uid = next_uid++;
				face_wardrobe.push_back(std::move(assoc));
			}
		}
	};

	if (root.is_array()) {
		if (kind == ConfigKind::Charset) {
			parse_charset_array(root);
		} else if (kind == ConfigKind::Face) {
			parse_face_array(root);
		} else {
			parse_battle_array(root);
		}
	} else if (root.is_object()) {
		if (kind == ConfigKind::Main) {
			if (root.contains("layers") && root["layers"].is_array()) {
				parse_battle_array(root["layers"]);
			} else if (root.contains("wardrobe") && root["wardrobe"].is_array()) {
				parse_battle_array(root["wardrobe"]);
			}
		}
		if (kind == ConfigKind::Main || kind == ConfigKind::Charset) {
			if (root.contains("charsets") && root["charsets"].is_array()) {
				parse_charset_array(root["charsets"]);
			} else if (root.contains("map_layers") && root["map_layers"].is_array()) {
				parse_charset_array(root["map_layers"]);
			}
		}
		if (kind == ConfigKind::Main || kind == ConfigKind::Face) {
			if (root.contains("facesets") && root["facesets"].is_array()) {
				parse_face_array(root["facesets"]);
			} else if (root.contains("faces") && root["faces"].is_array()) {
				parse_face_array(root["faces"]);
			}
		}
	}
#endif
}

void DynRpg::WardrobePlugin::ParseXml(Filesystem_Stream::InputStream& is, ConfigKind kind) {
	auto raw = Utils::ReadStream(is);
	std::string text(raw.begin(), raw.end());
	auto roots = ParseXmlDocument(std::move(text));

	auto apply_color_field = [](std::string_view key, std::string_view val, ColorMod& color) {
		ParseColorModToken(key, val, color);
		if (key == "r") {
			color.r = std::atoi(ToString(val).c_str());
		} else if (key == "g") {
			color.g = std::atoi(ToString(val).c_str());
		} else if (key == "b") {
			color.b = std::atoi(ToString(val).c_str());
		} else if (key == "sat") {
			color.sat = std::atoi(ToString(val).c_str());
		} else if (key == "var_r") {
			color.var_r = std::atoi(ToString(val).c_str());
		} else if (key == "var_g") {
			color.var_g = std::atoi(ToString(val).c_str());
		} else if (key == "var_b") {
			color.var_b = std::atoi(ToString(val).c_str());
		} else if (key == "angle" || key == "rot") {
			color.angle = std::atoi(ToString(val).c_str());
		} else if (key == "offset_x" || key == "x_offset") {
			color.offset_x = std::atoi(ToString(val).c_str());
		} else if (key == "offset_y" || key == "y_offset") {
			color.offset_y = std::atoi(ToString(val).c_str());
		} else if (key == "scale_x" || key == "x_scale") {
			color.scale_x = std::atoi(ToString(val).c_str());
		} else if (key == "scale_y" || key == "y_scale") {
			color.scale_y = std::atoi(ToString(val).c_str());
		} else if (key == "scale" || key == "zoom") {
			int sc = std::atoi(ToString(val).c_str());
			color.scale_x = sc;
			color.scale_y = sc;
		}
	};

	auto apply_condition_field = [](std::string_view key, std::string_view val, Condition& cond) {
		if (key == "actor_ids") {
			cond.actor_ids = ParseIntSet(val);
		} else if (key == "switch_id") {
			ParseNegatableId(val, cond.switch_id, cond.switch_value);
		} else if (key == "switch_value") {
			cond.switch_value = ParseBool(val, true);
		} else if (key == "variable_id") {
			cond.variable_id = std::atoi(ToString(val).c_str());
		} else if (key == "variable_op") {
			cond.variable_op = ParseVariableOp(val);
		} else if (key == "variable_value") {
			cond.variable_value = std::atoi(ToString(val).c_str());
		} else if (key == "state_id") {
			ParseNegatableId(val, cond.state_id, cond.has_state);
		} else if (key == "has_state") {
			cond.has_state = ParseBool(val, true);
		} else if (key == "hp_min") {
			cond.hp_min = std::atoi(ToString(val).c_str());
		} else if (key == "hp_max") {
			cond.hp_max = std::atoi(ToString(val).c_str());
		} else if (key == "sp_min") {
			cond.sp_min = std::atoi(ToString(val).c_str());
		} else if (key == "sp_max") {
			cond.sp_max = std::atoi(ToString(val).c_str());
		} else if (key == "defending") {
			cond.defending = ParseTriBool(val);
		} else if (key == "row") {
			cond.row = ParseRowCondition(val);
		}
	};

	auto apply_battle_field = [&](std::string_view key, std::string_view val, Associator& assoc) {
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
		} else if (key == "color" || key == "tint" || key == "tone" || key == "color_vars" || key == "tone_vars" || key == "act" || key == "palette" || key == "angle" || key == "rot" || key == "offset_x" || key == "offset_y" || key == "scale_x" || key == "scale_y" || key == "scale" || key == "zoom" || key == "r" || key == "g" || key == "b" || key == "sat" || key == "var_r" || key == "var_g" || key == "var_b") {
			apply_color_field(key, val, assoc.color);
		} else {
			apply_condition_field(key, val, assoc.cond);
		}
	};

	auto apply_charset_field = [&](std::string_view key, std::string_view val, CharsetAssociator& assoc) {
		if (key == "id" || key == "rule_id") {
			assoc.rule_id = ToString(val);
		} else if (key == "enabled") {
			assoc.enabled = ParseBool(val, true);
		} else if (key == "target_ids") {
			ParseCharsetTargets(val, assoc.target_ids, assoc.any_target, nullptr, nullptr);
		} else if (key == "map_ids") {
			assoc.map_ids = ParseIntSet(val);
		} else if (key == "base_charsets") {
			assoc.base_charsets = ParseBaseCharsets(val);
		} else if (key == "equip_slot") {
			assoc.equip_slot = ParseEquipSlot(val, true);
		} else if (key == "item_ids") {
			assoc.item_ids = ParseIntSet(val);
		} else if (key == "layer_charset") {
			assoc.layer_charset = ToString(val);
		} else if (key == "layer_index") {
			assoc.layer_index = std::atoi(ToString(val).c_str());
		} else if (key == "folder") {
			assoc.folder = NormalizeCharsetFolder(val);
		} else if (key == "drawing_layer" || key == "drawing_layers") {
			ParseDirectionLayers(val, assoc.drawing_layers, assoc.dir_enabled);
		} else if (key == "color" || key == "tint" || key == "tone" || key == "color_vars" || key == "tone_vars" || key == "act" || key == "palette" || key == "angle" || key == "rot" || key == "offset_x" || key == "offset_y" || key == "scale_x" || key == "scale_y" || key == "scale" || key == "zoom" || key == "r" || key == "g" || key == "b" || key == "sat" || key == "var_r" || key == "var_g" || key == "var_b") {
			apply_color_field(key, val, assoc.color);
		} else {
			apply_condition_field(key, val, assoc.cond);
		}
	};

	auto apply_face_field = [&](std::string_view key, std::string_view val, FaceAssociator& assoc) {
		if (key == "id" || key == "rule_id") {
			assoc.rule_id = ToString(val);
		} else if (key == "enabled") {
			assoc.enabled = ParseBool(val, true);
		} else if (key == "context" || key == "ctx") {
			assoc.context = ParseFaceContext(val);
		} else if (key == "base_faces") {
			assoc.base_faces = ParseBaseCharsets(val);
		} else if (key == "equip_slot") {
			assoc.equip_slot = ParseEquipSlot(val, true);
		} else if (key == "item_ids") {
			assoc.item_ids = ParseIntSet(val);
		} else if (key == "layer_faceset" || key == "layer_face") {
			assoc.layer_faceset = ToString(val);
		} else if (key == "layer_index") {
			assoc.layer_index = std::atoi(ToString(val).c_str());
		} else if (key == "folder") {
			assoc.folder = NormalizeFaceFolder(val);
		} else if (key == "drawing_layer") {
			assoc.drawing_layer = std::atoi(ToString(val).c_str());
		} else if (key == "ignore_flip" || key == "no_flip") {
			assoc.ignore_flip = ParseBool(val, true);
		} else if (key == "color" || key == "tint" || key == "tone" || key == "color_vars" || key == "tone_vars" || key == "act" || key == "palette" || key == "angle" || key == "rot" || key == "offset_x" || key == "offset_y" || key == "scale_x" || key == "scale_y" || key == "scale" || key == "zoom" || key == "r" || key == "g" || key == "b" || key == "sat" || key == "var_r" || key == "var_g" || key == "var_b") {
			apply_color_field(key, val, assoc.color);
		} else {
			apply_condition_field(key, val, assoc.cond);
		}
	};

	std::function<void(const XmlNode&)> process_node = [&](const XmlNode& node) {
		if (kind == ConfigKind::Main && (node.name == "layer" || node.name == "rule" || node.name == "entry" || node.name == "associator")) {
			Associator assoc;
			assoc.equip_slot = NONE_SLOT;
			bool has_actor_anim2_field = false;

			for (const auto& attr : node.attributes) {
				if (attr.first == "actor_anim2_ids") {
					has_actor_anim2_field = true;
				}
				apply_battle_field(attr.first, attr.second, assoc);
			}
			for (const auto& child : node.children) {
				if (child.name == "conditions") {
					for (const auto& cattr : child.attributes) {
						apply_condition_field(cattr.first, cattr.second, assoc.cond);
					}
					for (const auto& cchild : child.children) {
						apply_condition_field(cchild.name, cchild.text, assoc.cond);
					}
				} else {
					if (child.name == "actor_anim2_ids") {
						has_actor_anim2_field = true;
					}
					apply_battle_field(child.name, child.text, assoc);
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

		if ((kind == ConfigKind::Main || kind == ConfigKind::Charset) && (node.name == "charset" || node.name == "map_layer")) {
			CharsetAssociator assoc;
			for (const auto& attr : node.attributes) {
				apply_charset_field(attr.first, attr.second, assoc);
			}
			for (const auto& child : node.children) {
				if (child.name == "conditions") {
					for (const auto& cattr : child.attributes) {
						apply_condition_field(cattr.first, cattr.second, assoc.cond);
					}
					for (const auto& cchild : child.children) {
						apply_condition_field(cchild.name, cchild.text, assoc.cond);
					}
				} else {
					apply_charset_field(child.name, child.text, assoc);
				}
			}
			if (assoc.IsValid()) {
				assoc.uid = next_uid++;
				charset_wardrobe.push_back(std::move(assoc));
			}
			return;
		}

		if ((kind == ConfigKind::Main || kind == ConfigKind::Face) && (node.name == "faceset" || node.name == "face")) {
			FaceAssociator assoc;
			for (const auto& attr : node.attributes) {
				apply_face_field(attr.first, attr.second, assoc);
			}
			for (const auto& child : node.children) {
				if (child.name == "conditions") {
					for (const auto& cattr : child.attributes) {
						apply_condition_field(cattr.first, cattr.second, assoc.cond);
					}
					for (const auto& cchild : child.children) {
						apply_condition_field(cchild.name, cchild.text, assoc.cond);
					}
				} else {
					apply_face_field(child.name, child.text, assoc);
				}
			}
			if (assoc.IsValid()) {
				assoc.uid = next_uid++;
				face_wardrobe.push_back(std::move(assoc));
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
	character_bitmaps.clear();
	last_charset_signatures.clear();
	charset_asset_requests.clear();
	act_cache.clear();
	BumpCharsetVersion();

	active_config_file = default_config_file;
	config_loaded = false;
	LoadConfig(false);

	auto has_default_file = [](std::initializer_list<std::string_view> candidates) {
		auto fs = FileFinder::Game();
		if (!fs) {
			return false;
		}
		for (auto name : candidates) {
			if (!fs.FindFile("DynPlugins", name).empty()) {
				return true;
			}
		}
		return false;
	};

	if (!default_charset_config_file.empty() || has_default_file({ "DynWardrobeCharset.json", "DynWardrobeCharset.xml", "DynWardrobeCharset.csv" })) {
		active_charset_config_file = default_charset_config_file;
		charset_config_loaded = false;
		LoadCharsetConfig(false);
	}

	if (!default_face_config_file.empty() || has_default_file({ "DynWardrobeFace.json", "DynWardrobeFace.xml", "DynWardrobeFace.csv" })) {
		active_face_config_file = default_face_config_file;
		face_config_loaded = false;
		LoadFaceConfig(false);
	}
}

void DynRpg::WardrobePlugin::OnLoadGame() {
	in_battle = false;
	actor_poses.clear();
	last_signatures.clear();
	asset_requests.clear();
	character_bitmaps.clear();
	last_charset_signatures.clear();
	charset_asset_requests.clear();
	act_cache.clear();
	BumpCharsetVersion();

	active_config_file = default_config_file;
	config_loaded = false;
	LoadConfig(false);

	auto has_default_file = [](std::initializer_list<std::string_view> candidates) {
		auto fs = FileFinder::Game();
		if (!fs) {
			return false;
		}
		for (auto name : candidates) {
			if (!fs.FindFile("DynPlugins", name).empty()) {
				return true;
			}
		}
		return false;
	};

	if (!default_charset_config_file.empty() || has_default_file({ "DynWardrobeCharset.json", "DynWardrobeCharset.xml", "DynWardrobeCharset.csv" })) {
		active_charset_config_file = default_charset_config_file;
		charset_config_loaded = false;
		LoadCharsetConfig(false);
	}

	if (!default_face_config_file.empty() || has_default_file({ "DynWardrobeFace.json", "DynWardrobeFace.xml", "DynWardrobeFace.csv" })) {
		active_face_config_file = default_face_config_file;
		face_config_loaded = false;
		LoadFaceConfig(false);
	}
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

int DynRpg::WardrobePlugin::GetCharacterTargetId(const Game_Character& ch) const {
	switch (ch.GetType()) {
		case Game_Character::Player:
			return Game_Character::CharPlayer;
		case Game_Character::Vehicle:
			return Game_Character::CharPlayer + static_cast<int>(static_cast<const Game_Vehicle&>(ch).GetVehicleType());
		case Game_Character::Event:
			return static_cast<const Game_Event&>(ch).GetId();
	}
	return 0;
}

DynRpg::WardrobePlugin::CharsetSignature DynRpg::WardrobePlugin::ComputeCharsetSignature(const Game_Character& ch, int target_id, int map_id, const Game_Actor* lead_actor) const {
	CharsetSignature sig;
	sig.map_id = map_id;
	sig.base_name = ToString(ch.GetSpriteName());
	sig.base_index = ch.GetSpriteIndex();
	if (target_id == Game_Character::CharPlayer && lead_actor) {
		sig.equipped = {
			lead_actor->GetWeaponId(),
			lead_actor->GetShieldId(),
			lead_actor->GetArmorId(),
			lead_actor->GetHelmetId(),
			lead_actor->GetAccessoryId()
		};
	}
	for (const auto& assoc : charset_wardrobe) {
		if (assoc.MatchesCharacter(ch, target_id, map_id, lead_actor)) {
			sig.active_uids.push_back(assoc.uid);
		}
	}
	return sig;
}

bool DynRpg::WardrobePlugin::HasCharsetSignatureChanged() const {
	if (Game_Map::GetMapId() != last_charset_map_id) {
		return true;
	}

	const Game_Actor* lead_actor = Main_Data::game_party ? Main_Data::game_party->GetActor(0) : nullptr;
	const int map_id = Game_Map::GetMapId();
	size_t count = 0;
	bool changed = false;

	ForEachMapCharacter([&](const Game_Character& ch) {
		if (changed || ch.GetTileId() != 0 || ch.GetSpriteName().empty()) {
			return;
		}
		int target_id = GetCharacterTargetId(ch);
		auto it = last_charset_signatures.find(target_id);
		if (it == last_charset_signatures.end()) {
			changed = true;
			return;
		}
		++count;
		if (ComputeCharsetSignature(ch, target_id, map_id, lead_actor) != it->second) {
			changed = true;
		}
	});

	return changed || count != last_charset_signatures.size();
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

	if (scene == Scene::Map && !config_load_pending && !charset_config_load_pending && charset_asset_requests.empty() && !charset_wardrobe.empty()) {
		if (HasCharsetSignatureChanged()) {
			UpdateCharacters(false);
		}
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
			} else if (key == "color" || key == "tint" || key == "tone" || key == "color_vars" || key == "tone_vars" || key == "act" || key == "palette" || key == "angle" || key == "rot" || key == "offset_x" || key == "offset_y" || key == "scale_x" || key == "scale_y" || key == "scale" || key == "zoom") {
				ParseColorModToken(key, val, assoc.color);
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

bool DynRpg::WardrobePlugin::HandleCharsetSetCommand(dyn_arg_list args, Game_Interpreter* interpreter) {
	if (args.size() < 5) {
		Output::Warning("dynwardrobe_charset_set: Expected at least 5 arguments");
		return false;
	}

	CharsetAssociator assoc;
	ParseCharsetTargets(args[0], assoc.target_ids, assoc.any_target, &instance, interpreter);
	assoc.base_charsets = ParseBaseCharsets(args[1]);
	assoc.layer_charset = ToString(StripQuotes(args[2]));
	assoc.layer_index = std::atoi(ToString(StripQuotes(args[3])).c_str());
	ParseDirectionLayers(args[4], assoc.drawing_layers, assoc.dir_enabled);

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
			} else if (key == "color" || key == "tint" || key == "tone" || key == "color_vars" || key == "tone_vars" || key == "act" || key == "palette" || key == "angle" || key == "rot" || key == "offset_x" || key == "offset_y" || key == "scale_x" || key == "scale_y" || key == "scale" || key == "zoom") {
				ParseColorModToken(key, val, assoc.color);
			} else if (key == "folder") {
				assoc.folder = NormalizeCharsetFolder(val);
			} else if (key == "maps" || key == "map_ids") {
				assoc.map_ids = ParseIntSet(val);
			} else if (key == "slot" || key == "equip_slot") {
				assoc.equip_slot = ParseEquipSlot(val, true);
			} else if (key == "items" || key == "item_ids") {
				assoc.item_ids = ParseIntSet(val);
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
			} else if (key == "row") {
				assoc.cond.row = ParseRowCondition(val);
			} else if (key == "enabled") {
				assoc.enabled = ParseBool(val, true);
			}
		}
	} else {
		if (args.size() > 5) {
			assoc.item_ids = ParseIntSet(args[5]);
		}
		if (args.size() > 6) {
			assoc.equip_slot = ParseEquipSlot(args[6], true);
		}
		if (args.size() > 7) {
			assoc.rule_id = ToString(StripQuotes(args[7]));
		}
		if (args.size() > 8 && !Utils::TrimWhitespace(args[8]).empty()) {
			assoc.folder = NormalizeCharsetFolder(args[8]);
		}
		if (args.size() > 9) {
			assoc.map_ids = ParseIntSet(args[9]);
		}
		if (args.size() > 10) {
			assoc.cond.actor_ids = ParseIntSet(args[10]);
		}
		if (args.size() > 11) {
			ParseNegatableId(args[11], assoc.cond.switch_id, assoc.cond.switch_value);
		}
		if (args.size() > 12) {
			assoc.cond.variable_id = std::atoi(ToString(StripQuotes(args[12])).c_str());
		}
		if (args.size() > 13) {
			assoc.cond.variable_op = ParseVariableOp(args[13]);
		}
		if (args.size() > 14) {
			assoc.cond.variable_value = std::atoi(ToString(StripQuotes(args[14])).c_str());
		}
		if (args.size() > 15) {
			ParseNegatableId(args[15], assoc.cond.state_id, assoc.cond.has_state);
		}
		if (args.size() > 16) {
			assoc.enabled = ParseBool(args[16], true);
		}
	}

	if (!assoc.IsValid()) {
		Output::Warning("dynwardrobe_charset_set: Invalid charset parameters");
		return false;
	}

	UpsertCharsetRule(std::move(assoc));
	return true;
}

bool DynRpg::WardrobePlugin::HandleFaceSetCommand(dyn_arg_list args) {
	if (args.size() < 4) {
		Output::Warning("dynwardrobe_face_set: Expected at least 4 arguments");
		return false;
	}

	FaceAssociator assoc;
	assoc.base_faces = ParseBaseCharsets(args[0]);
	assoc.layer_faceset = ToString(StripQuotes(args[1]));
	assoc.layer_index = std::atoi(ToString(StripQuotes(args[2])).c_str());
	assoc.drawing_layer = std::atoi(ToString(StripQuotes(args[3])).c_str());

	bool has_named_args = false;
	for (size_t i = 4; i < args.size(); ++i) {
		if (args[i].find('=') != std::string::npos) {
			has_named_args = true;
			break;
		}
	}

	if (has_named_args) {
		for (size_t i = 4; i < args.size(); ++i) {
			std::string_view token = StripQuotes(args[i]);
			auto eq_pos = token.find('=');
			if (eq_pos == std::string_view::npos) {
				continue;
			}
			std::string key = Utils::LowerCase(Utils::TrimWhitespace(token.substr(0, eq_pos)));
			std::string_view val = Utils::TrimWhitespace(token.substr(eq_pos + 1));

			if (key == "id" || key == "rule_id") {
				assoc.rule_id = ToString(val);
			} else if (key == "color" || key == "tint" || key == "tone" || key == "color_vars" || key == "tone_vars" || key == "act" || key == "palette" || key == "angle" || key == "rot" || key == "offset_x" || key == "offset_y" || key == "scale_x" || key == "scale_y" || key == "scale" || key == "zoom") {
				ParseColorModToken(key, val, assoc.color);
			} else if (key == "folder") {
				assoc.folder = NormalizeFaceFolder(val);
			} else if (key == "context" || key == "ctx") {
				assoc.context = ParseFaceContext(val);
			} else if (key == "ignore_flip" || key == "no_flip") {
				assoc.ignore_flip = ParseBool(val, true);
			} else if (key == "slot" || key == "equip_slot") {
				assoc.equip_slot = ParseEquipSlot(val, true);
			} else if (key == "items" || key == "item_ids") {
				assoc.item_ids = ParseIntSet(val);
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
			} else if (key == "enabled") {
				assoc.enabled = ParseBool(val, true);
			}
		}
	} else {
		if (args.size() > 4) {
			assoc.item_ids = ParseIntSet(args[4]);
		}
		if (args.size() > 5) {
			assoc.equip_slot = ParseEquipSlot(args[5], true);
		}
		if (args.size() > 6) {
			assoc.ignore_flip = ParseBool(args[6], false);
		}
		if (args.size() > 7) {
			assoc.rule_id = ToString(StripQuotes(args[7]));
		}
		if (args.size() > 8 && !Utils::TrimWhitespace(args[8]).empty()) {
			assoc.folder = NormalizeFaceFolder(args[8]);
		}
		if (args.size() > 9) {
			assoc.context = ParseFaceContext(args[9]);
		}
		if (args.size() > 10) {
			assoc.cond.actor_ids = ParseIntSet(args[10]);
		}
		if (args.size() > 11) {
			ParseNegatableId(args[11], assoc.cond.switch_id, assoc.cond.switch_value);
		}
		if (args.size() > 12) {
			assoc.cond.variable_id = std::atoi(ToString(StripQuotes(args[12])).c_str());
		}
		if (args.size() > 13) {
			assoc.cond.variable_op = ParseVariableOp(args[13]);
		}
		if (args.size() > 14) {
			assoc.cond.variable_value = std::atoi(ToString(StripQuotes(args[14])).c_str());
		}
		if (args.size() > 15) {
			ParseNegatableId(args[15], assoc.cond.state_id, assoc.cond.has_state);
		}
		if (args.size() > 16) {
			assoc.enabled = ParseBool(args[16], true);
		}
	}

	if (!assoc.IsValid()) {
		Output::Warning("dynwardrobe_face_set: Invalid face parameters");
		return false;
	}

	UpsertFaceRule(std::move(assoc));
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

bool DynRpg::WardrobePlugin::RemoveCharsetRules(dyn_arg_list args, Game_Interpreter* interpreter) {
	if (args.empty()) {
		return false;
	}

	size_t before = charset_wardrobe.size();
	if (args.size() == 1) {
		std::string_view id = StripQuotes(args[0]);
		charset_wardrobe.erase(std::remove_if(charset_wardrobe.begin(), charset_wardrobe.end(), [&](const CharsetAssociator& a) {
			return !a.rule_id.empty() && a.rule_id == id;
		}), charset_wardrobe.end());
	} else if (args.size() >= 3) {
		std::set<int> targets;
		bool any_target = false;
		ParseCharsetTargets(args[0], targets, any_target, &instance, interpreter);
		std::string_view layer_cs = StripQuotes(args[1]);
		bool any_idx = IsWildcardToken(args[2]);
		int layer_idx = std::atoi(ToString(StripQuotes(args[2])).c_str());

		charset_wardrobe.erase(std::remove_if(charset_wardrobe.begin(), charset_wardrobe.end(), [&](const CharsetAssociator& a) {
			if (!any_target && (a.any_target || a.target_ids != targets)) {
				return false;
			}
			if (!IsWildcardToken(layer_cs) && Utils::StrICmp(a.layer_charset, layer_cs) != 0) {
				return false;
			}
			if (!any_idx && a.layer_index != layer_idx) {
				return false;
			}
			return true;
		}), charset_wardrobe.end());
	}
	return charset_wardrobe.size() != before;
}

bool DynRpg::WardrobePlugin::RemoveFaceRules(dyn_arg_list args) {
	if (args.empty()) {
		return false;
	}

	size_t before = face_wardrobe.size();
	if (args.size() == 1) {
		std::string_view id = StripQuotes(args[0]);
		face_wardrobe.erase(std::remove_if(face_wardrobe.begin(), face_wardrobe.end(), [&](const FaceAssociator& a) {
			return !a.rule_id.empty() && a.rule_id == id;
		}), face_wardrobe.end());
	} else if (args.size() >= 3) {
		auto bases = ParseBaseCharsets(args[0]);
		std::string_view layer_fs = StripQuotes(args[1]);
		bool any_idx = IsWildcardToken(args[2]);
		int layer_idx = std::atoi(ToString(StripQuotes(args[2])).c_str());

		face_wardrobe.erase(std::remove_if(face_wardrobe.begin(), face_wardrobe.end(), [&](const FaceAssociator& a) {
			if (!bases.empty() && a.base_faces != bases) {
				return false;
			}
			if (!IsWildcardToken(layer_fs) && Utils::StrICmp(a.layer_faceset, layer_fs) != 0) {
				return false;
			}
			if (!any_idx && a.layer_index != layer_idx) {
				return false;
			}
			return true;
		}), face_wardrobe.end());
	}
	return face_wardrobe.size() != before;
}

bool DynRpg::WardrobePlugin::Invoke(std::string_view func, dyn_arg_list args, bool& do_yield, Game_Interpreter* interpreter) {
	if (func == "dynwardrobe_update") {
		do_yield = !UpdateActors(true);
		if (!UpdateCharacters(true)) {
			do_yield = true;
		}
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
		if (!UpdateCharacters(true)) {
			do_yield = true;
		}
		return true;
	}
	if (func == "dynwardrobe_charset_update") {
		do_yield = !UpdateCharacters(true);
		return true;
	}
	if (func == "dynwardrobe_charset_set") {
		if (HandleCharsetSetCommand(args, interpreter)) {
			do_yield = !UpdateCharacters(true);
		}
		return true;
	}
	if (func == "dynwardrobe_charset_remove") {
		if (RemoveCharsetRules(args, interpreter)) {
			do_yield = !UpdateCharacters(true);
		}
		return true;
	}
	if (func == "dynwardrobe_charset_clear") {
		charset_wardrobe.clear();
		UpdateCharacters(false);
		return true;
	}
	if (func == "dynwardrobe_charset_load") {
		if (args.empty()) {
			Output::Warning("dynwardrobe_charset_load: Missing config file path");
			return true;
		}
		active_charset_config_file = ToString(StripQuotes(args[0]));
		charset_config_loaded = false;
		if (!LoadCharsetConfig(true)) {
			do_yield = true;
			return true;
		}
		do_yield = !UpdateCharacters(true);
		return true;
	}
	if (func == "dynwardrobe_face_set") {
		HandleFaceSetCommand(args);
		return true;
	}
	if (func == "dynwardrobe_face_remove") {
		RemoveFaceRules(args);
		return true;
	}
	if (func == "dynwardrobe_face_clear") {
		face_wardrobe.clear();
		return true;
	}
	if (func == "dynwardrobe_face_load") {
		if (args.empty()) {
			Output::Warning("dynwardrobe_face_load: Missing config file path");
			return true;
		}
		active_face_config_file = ToString(StripQuotes(args[0]));
		face_config_loaded = false;
		if (!LoadFaceConfig(true)) {
			do_yield = true;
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
		static const ColorMod default_color{};

		for (const auto& assoc : wardrobe) {
			if (!base_drawn && assoc.drawing_layer >= 0) {
				AppendAnim2Layers(base_anim2_id, true, default_color, poses);
				base_drawn = true;
			}

			if (assoc.MatchesActorAndEquip(*actor, base_anim2_id)) {
				AppendAnim2Layers(assoc.item_anim2_id, false, assoc.color, poses);
			}
		}

		if (!base_drawn) {
			AppendAnim2Layers(base_anim2_id, true, default_color, poses);
		}
	}
}

void DynRpg::WardrobePlugin::AppendAnim2Layers(int anim2_id, bool is_base, const ColorMod& color_mod, std::array<PoseLayerList, num_actor_poses>& dst_poses) {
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
			if (color_mod.IsActive()) {
				const ActPalette* pal = (color_mod.mode == ColorMod::ActPaletteFile) ? GetOrLoadActPalette(color_mod.act_filename) : nullptr;
				BitmapRef processed = ApplyTransformAndColor(*src_bitmap, src_rect, color_mod, false, 0, 0, 0, pal);
				if (processed) {
					layers.back().charset->Blit(color_mod.offset_x, color_mod.offset_y, *processed, processed->GetRect(), Opacity::Opaque());
				}
			} else {
				layers.back().charset->Blit(0, 0, *src_bitmap, src_rect, Opacity::Opaque());
			}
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

void DynRpg::WardrobePlugin::BumpCharsetVersion() {
	++charset_version;
}

uint64_t DynRpg::WardrobePlugin::GetCharacterWardrobeVersion() const {
	return charset_version;
}

bool DynRpg::WardrobePlugin::UpdateCharacters(bool allow_async_yield) {
	if (!config_loaded && !LoadConfig(allow_async_yield)) {
		return false;
	}
	if (!charset_config_loaded && !LoadCharsetConfig(allow_async_yield)) {
		return false;
	}

	if (charset_wardrobe.empty() || Game_Map::GetMapId() <= 0) {
		if (!character_bitmaps.empty()) {
			character_bitmaps.clear();
			last_charset_signatures.clear();
			last_charset_map_id = Game_Map::GetMapId();
			BumpCharsetVersion();
		}
		return true;
	}

	charset_asset_requests.clear();
	std::vector<std::pair<std::string, std::string>> required_files;

	const Game_Actor* lead_actor = Main_Data::game_party ? Main_Data::game_party->GetActor(0) : nullptr;
	const int map_id = Game_Map::GetMapId();

	ForEachMapCharacter([&](const Game_Character& ch) {
		if (ch.GetTileId() != 0 || ch.GetSpriteName().empty()) {
			return;
		}
		int target_id = GetCharacterTargetId(ch);
		bool any_match = false;
		for (const auto& assoc : charset_wardrobe) {
			if (assoc.MatchesCharacter(ch, target_id, map_id, lead_actor)) {
				required_files.emplace_back(assoc.folder, assoc.layer_charset);
				any_match = true;
			}
		}
		if (any_match) {
			required_files.emplace_back("CharSet", ToString(ch.GetSpriteName()));
		}
	});

	std::sort(required_files.begin(), required_files.end());
	required_files.erase(std::unique(required_files.begin(), required_files.end()), required_files.end());

	std::vector<FileRequestAsync*> pending_requests;
	for (const auto& [folder, name] : required_files) {
		auto* req = AsyncHandler::RequestFile(folder, name);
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
			charset_asset_requests.push_back(req->Bind([this](FileRequestResult*) {
				if (!AsyncHandler::IsGraphicFilePending()) {
					charset_asset_requests.clear();
					BuildCharacterCharsets();
				}
			}));
			req->Start();
		}
		return false;
	}

	BuildCharacterCharsets();
	return true;
}

void DynRpg::WardrobePlugin::BuildCharacterCharsets() {
	character_bitmaps.clear();
	last_charset_signatures.clear();
	last_charset_map_id = Game_Map::GetMapId();

	if (charset_wardrobe.empty() || last_charset_map_id <= 0) {
		BumpCharsetVersion();
		return;
	}

	const Game_Actor* lead_actor = Main_Data::game_party ? Main_Data::game_party->GetActor(0) : nullptr;

	ForEachMapCharacter([&](const Game_Character& ch) {
		if (ch.GetTileId() != 0 || ch.GetSpriteName().empty()) {
			return;
		}
		int target_id = GetCharacterTargetId(ch);
		last_charset_signatures[target_id] = ComputeCharsetSignature(ch, target_id, last_charset_map_id, lead_actor);

		std::vector<const CharsetAssociator*> matched;
		for (const auto& assoc : charset_wardrobe) {
			if (assoc.MatchesCharacter(ch, target_id, last_charset_map_id, lead_actor)) {
				matched.push_back(&assoc);
			}
		}
		if (matched.empty()) {
			return;
		}

		BitmapRef base_bmp = Cache::Charset(ch.GetSpriteName());
		if (!base_bmp) {
			return;
		}

		Rect base_rect = Sprite_Character::GetCharacterRect(ch.GetSpriteName(), ch.GetSpriteIndex(), base_bmp->GetRect());
		int slot_w = base_rect.width;
		int slot_h = base_rect.height;
		int base_frame_w = slot_w / 3;
		int base_frame_h = slot_h / 4;
		if (base_frame_w <= 0 || base_frame_h <= 0) {
			return;
		}

		BitmapRef dst = Bitmap::Create(slot_w, slot_h, true);
		dst->Clear();

		for (int d = 0; d < 4; ++d) {
			std::vector<const CharsetAssociator*> dir_rules = matched;
			std::stable_sort(dir_rules.begin(), dir_rules.end(), [d](const CharsetAssociator* a, const CharsetAssociator* b) {
				return a->drawing_layers[d] < b->drawing_layers[d];
			});

			bool base_drawn = false;
			for (const CharsetAssociator* rule : dir_rules) {
				if (!base_drawn && rule->drawing_layers[d] >= 0) {
					dst->Blit(0, d * base_frame_h, *base_bmp, Rect(base_rect.x, base_rect.y + d * base_frame_h, slot_w, base_frame_h), Opacity::Opaque());
					base_drawn = true;
				}
				if (!rule->dir_enabled[d]) {
					continue;
				}

				BitmapRef layer_bmp = (rule->folder == "Picture")
					? Cache::Picture(rule->layer_charset, true)
					: Cache::Charset(rule->layer_charset);
				if (!layer_bmp || !layer_bmp->pixels()) {
					continue;
				}

				Rect layer_rect;
				if (rule->folder == "Picture" && (layer_bmp->GetWidth() <= slot_w || layer_bmp->GetWidth() == 72)) {
					layer_rect = layer_bmp->GetRect();
				} else {
					layer_rect = Sprite_Character::GetCharacterRect(rule->layer_charset, rule->layer_index, layer_bmp->GetRect());
				}

				int layer_frame_w = layer_rect.width / 3;
				int layer_frame_h = layer_rect.height / 4;
				if (layer_frame_w <= 0 || layer_frame_h <= 0) {
					continue;
				}

				bool has_key = false;
				uint8_t key_r = 0, key_g = 0, key_b = 0;
				const auto* tl = reinterpret_cast<const uint8_t*>(layer_bmp->pixels());
				if (tl[3] == 255) {
					if (tl[2] == 0 && tl[1] == 255 && tl[0] == 0) {
						has_key = true;
						key_r = 0;
						key_g = 255;
						key_b = 0;
					} else if (tl[2] == 255 && tl[1] == 0 && tl[0] == 255) {
						has_key = true;
						key_r = 255;
						key_g = 0;
						key_b = 255;
					}
				}

				const ActPalette* pal = (rule->color.mode == ColorMod::ActPaletteFile) ? GetOrLoadActPalette(rule->color.act_filename) : nullptr;

				for (int f = 0; f < 3; ++f) {
					Rect src_frame(
						layer_rect.x + f * layer_frame_w,
						layer_rect.y + d * layer_frame_h,
						layer_frame_w,
						layer_frame_h
					);

					BitmapRef processed;
					if (rule->color.IsActive() || has_key) {
						processed = ApplyTransformAndColor(*layer_bmp, src_frame, rule->color, has_key, key_r, key_g, key_b, pal);
					}

					const Bitmap& blit_source = processed ? *processed : *layer_bmp;
					Rect blit_rect = processed ? processed->GetRect() : src_frame;

					int dst_x = f * base_frame_w + (base_frame_w - blit_rect.width) / 2 + rule->color.offset_x;
					int dst_y = d * base_frame_h + (base_frame_h - blit_rect.height) + rule->color.offset_y;

					dst->Blit(dst_x, dst_y, blit_source, blit_rect, Opacity::Opaque());
				}
			}

			if (!base_drawn) {
				dst->Blit(0, d * base_frame_h, *base_bmp, Rect(base_rect.x, base_rect.y + d * base_frame_h, slot_w, base_frame_h), Opacity::Opaque());
			}
		}

		character_bitmaps[target_id] = dst;
	});

	BumpCharsetVersion();
}

BitmapRef DynRpg::WardrobePlugin::GetCharacterCharsetBitmap(const Game_Character& character) {
	if (charset_wardrobe.empty()) {
		return {};
	}
	if (Game_Map::GetMapId() > 0 && Game_Map::GetMapId() != last_charset_map_id && !config_load_pending && !charset_config_load_pending) {
		UpdateCharacters(false);
	}
	int target_id = GetCharacterTargetId(character);
	auto it = character_bitmaps.find(target_id);
	if (it == character_bitmaps.end()) {
		return {};
	}
	return it->second;
}

void DynRpg::WardrobePlugin::CompositeFace(std::weak_ptr<Bitmap> dst_weak, std::string face_name, int face_index, int cx, int cy, bool flip, std::vector<FaceAssociator> matched) const {
	BitmapRef dst_contents = dst_weak.lock();
	if (!dst_contents) {
		return;
	}

	BitmapRef base_bmp = Cache::Faceset(face_name);
	if (!base_bmp) {
		return;
	}

	Rect base_src(0, 0, 48, 48);
	if (base_bmp->GetWidth() > 48 || base_bmp->GetHeight() > 48) {
		base_src.x = (face_index % 4) * 48;
		base_src.y = (face_index / 4) * 48;
	}

	BitmapRef final_bmp = Bitmap::Create(48, 48, true);
	BitmapRef flippable_bmp = Bitmap::Create(48, 48, true);
	final_bmp->Clear();
	flippable_bmp->Clear();

	auto draw_layer = [this](Bitmap& target, const FaceAssociator& rule) {
		if (!FileFinder::OpenImage(rule.folder, rule.layer_faceset)) {
			return;
		}
		BitmapRef layer_bmp = (rule.folder == "Picture")
			? Cache::Picture(rule.layer_faceset, true)
			: Cache::Faceset(rule.layer_faceset);
		if (!layer_bmp || !layer_bmp->pixels()) {
			return;
		}

		Rect src_rect;
		bool needs_scaling = false;

		if (rule.folder == "Picture") {
			src_rect = layer_bmp->GetRect();
			if (layer_bmp->GetWidth() != 48 || layer_bmp->GetHeight() != 48) {
				needs_scaling = true;
			}
		} else {
			if (layer_bmp->GetWidth() > 48 || layer_bmp->GetHeight() > 48) {
				src_rect = Rect((rule.layer_index % 4) * 48, (rule.layer_index / 4) * 48, 48, 48);
			} else {
				src_rect = layer_bmp->GetRect();
			}
		}

		bool has_key = false;
		uint8_t key_r = 0, key_g = 0, key_b = 0;
		const auto* tl = reinterpret_cast<const uint8_t*>(layer_bmp->pixels());
		uint8_t tl_b = tl[0];
		uint8_t tl_g = tl[1];
		uint8_t tl_r = tl[2];
		uint8_t tl_a = tl[3];

		if (tl_a == 255) {
			if (tl_r == 0 && tl_g == 255 && tl_b == 0) {
				has_key = true;
				key_r = 0;
				key_g = 255;
				key_b = 0;
			} else if (tl_r == 255 && tl_g == 0 && tl_b == 255) {
				has_key = true;
				key_r = 255;
				key_g = 0;
				key_b = 255;
			}
		}

		BitmapRef processed;
		if (rule.color.IsActive() || has_key) {
			const ActPalette* pal = (rule.color.mode == ColorMod::ActPaletteFile) ? GetOrLoadActPalette(rule.color.act_filename) : nullptr;
			processed = ApplyTransformAndColor(*layer_bmp, src_rect, rule.color, has_key, key_r, key_g, key_b, pal);
		}

		const Bitmap& blit_source = processed ? *processed : *layer_bmp;
		Rect blit_rect = processed ? processed->GetRect() : src_rect;

		int ox = rule.color.offset_x;
		int oy = rule.color.offset_y;

		if (needs_scaling || rule.color.scale_x != 100 || rule.color.scale_y != 100 || rule.color.angle != 0) {
			target.StretchBlit(Rect(ox, oy, 48, 48), blit_source, blit_rect, Opacity::Opaque());
		} else {
			target.Blit(ox, oy, blit_source, blit_rect, Opacity::Opaque());
		}
	};

	for (const auto& rule : matched) {
		if (rule.ignore_flip && rule.drawing_layer < 0) {
			draw_layer(*final_bmp, rule);
		}
	}

	bool base_drawn = false;
	for (const auto& rule : matched) {
		if (!base_drawn && rule.drawing_layer >= 0) {
			flippable_bmp->Blit(0, 0, *base_bmp, base_src, Opacity::Opaque());
			base_drawn = true;
		}
		if (!rule.ignore_flip) {
			draw_layer(*flippable_bmp, rule);
		}
	}
	if (!base_drawn) {
		flippable_bmp->Blit(0, 0, *base_bmp, base_src, Opacity::Opaque());
	}

	if (flip) {
		flippable_bmp->Flip(true, false);
	}
	final_bmp->Blit(0, 0, *flippable_bmp, flippable_bmp->GetRect(), Opacity::Opaque());

	for (const auto& rule : matched) {
		if (rule.ignore_flip && rule.drawing_layer >= 0) {
			draw_layer(*final_bmp, rule);
		}
	}

	dst_contents->Blit(cx, cy, *final_bmp, final_bmp->GetRect(), Opacity::Opaque());
}

bool DynRpg::WardrobePlugin::TryDrawWardrobeFace(BitmapRef dst_contents, std::string_view face_name, int face_index, int cx, int cy, bool flip, const Game_Actor* actor, std::vector<FileRequestBinding>& out_bindings) {
	if (!dst_contents || face_wardrobe.empty()) {
		return false;
	}

	FaceContext active_ctx = FACE_CTX_MESSAGE;
	if (actor) {
		active_ctx = FACE_CTX_ACTOR;
	} else if (Scene::instance && (Scene::instance->type == Scene::Save || Scene::instance->type == Scene::Load || Scene::instance->type == Scene::File)) {
		active_ctx = FACE_CTX_SAVE;
	}

	std::vector<FaceAssociator> matched;
	for (const auto& assoc : face_wardrobe) {
		if (assoc.MatchesFace(face_name, face_index, active_ctx, actor)) {
			matched.push_back(assoc);
		}
	}
	if (matched.empty()) {
		return false;
	}

	std::vector<FileRequestAsync*> pending_requests;
	auto check_req = [&](std::string_view folder, std::string_view name) {
		auto* req = AsyncHandler::RequestFile(folder, name);
		req->SetGraphicFile(true);
		if (!req->IsReady()) {
			pending_requests.push_back(req);
		}
	};

	check_req("FaceSet", face_name);
	for (const auto& rule : matched) {
		check_req(rule.folder, rule.layer_faceset);
	}

	std::weak_ptr<Bitmap> dst_weak = dst_contents;
	std::string face_name_str = ToString(face_name);

	if (!pending_requests.empty()) {
		auto remaining = std::make_shared<size_t>(pending_requests.size());
		for (auto* req : pending_requests) {
			out_bindings.push_back(req->Bind([this, dst_weak, face_name_str, face_index, cx, cy, flip, matched, remaining](FileRequestResult*) {
				if (--(*remaining) == 0) {
					CompositeFace(dst_weak, face_name_str, face_index, cx, cy, flip, matched);
				}
			}));
			req->Start();
		}
		return true;
	}

	CompositeFace(dst_weak, std::move(face_name_str), face_index, cx, cy, flip, std::move(matched));
	return true;
}
