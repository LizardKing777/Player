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
// Extended to support AnimType_battle (Battle Animation) layers in EasyRPG

// Headers
#include "dynrpg_wardrobe.h"
#include "async_handler.h"
#include "bitmap.h"
#include "cache.h"
#include "filefinder.h"
#include "game_actor.h"
#include "game_battle.h"
#include "game_party.h"
#include "main_data.h"
#include "output.h"
#include "sprite_actor.h"
#include "utils.h"

#include <lcf/data.h>
#include <lcf/reader_util.h>
#include <algorithm>
#include <cstdlib>
#include <tuple>

namespace {
	enum WardrobeCSVIndex {
		ITEM_CSV_INDEX = 1,
		EQUIP_SLOT_CSV_INDEX = 2,
		ITEM_ANIM2_CSV_INDEX = 4,
		DRAWING_LAYER_CSV_INDEX = 5,
		ACTOR_ANIM2_CSV_INDEX = 7
	};

	std::set<int> ParseIntSet(std::string_view data) {
		data = Utils::TrimWhitespace(data);
		if (data.size() >= 2 && data.front() == '"' && data.back() == '"') {
			data = data.substr(1, data.size() - 2);
		}

		std::set<int> result;
		auto tokens = Utils::Tokenize(data, [](char32_t c) { return c == ';'; });
		for (const auto& token : tokens) {
			auto trimmed = Utils::TrimWhitespace(token);
			if (!trimmed.empty()) {
				result.insert(std::atoi(ToString(trimmed).c_str()));
			}
		}
		return result;
	}

	DynRpg::WardrobePlugin::EquipSlot ParseEquipSlot(std::string_view str) {
		str = Utils::TrimWhitespace(str);
		if (str == "ACCESSORY") {
			return DynRpg::WardrobePlugin::ACCESSORY_SLOT;
		}
		if (str == "ARMOR") {
			return DynRpg::WardrobePlugin::ARMOR_SLOT;
		}
		if (str == "HELMET") {
			return DynRpg::WardrobePlugin::HELMET_SLOT;
		}
		if (str == "WEAPON") {
			return DynRpg::WardrobePlugin::WEAPON_SLOT;
		}
		if (str == "SHIELD") {
			return DynRpg::WardrobePlugin::SHIELD_SLOT;
		}
		return DynRpg::WardrobePlugin::INVALID_SLOT;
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
}

bool DynRpg::WardrobePlugin::Associator::operator==(const Associator& rhs) const {
	return std::tie(drawing_layer, equip_slot, item_anim2_id, actor_anim2_ids, item_ids) ==
		std::tie(rhs.drawing_layer, rhs.equip_slot, rhs.item_anim2_id, rhs.actor_anim2_ids, rhs.item_ids);
}

bool DynRpg::WardrobePlugin::Associator::operator<(const Associator& rhs) const {
	return std::tie(drawing_layer, equip_slot, item_anim2_id, actor_anim2_ids, item_ids) <
		std::tie(rhs.drawing_layer, rhs.equip_slot, rhs.item_anim2_id, rhs.actor_anim2_ids, rhs.item_ids);
}

bool DynRpg::WardrobePlugin::Associator::IsValid() const {
	if (equip_slot == INVALID_SLOT) {
		return false;
	}
	const int anim2_count = static_cast<int>(lcf::Data::battleranimations.size());
	if (item_anim2_id < 1 || item_anim2_id > anim2_count) {
		return false;
	}
	if (actor_anim2_ids.empty()) {
		return false;
	}
	for (int id : actor_anim2_ids) {
		if (id < 1 || id > anim2_count) {
			return false;
		}
	}
	if (item_ids.empty()) {
		return false;
	}
	const int item_count = static_cast<int>(lcf::Data::items.size());
	for (int id : item_ids) {
		if (id < 0 || id > item_count) {
			return false;
		}
	}
	return true;
}

DynRpg::WardrobePlugin::WardrobePlugin(Game_DynRpg& instance) :
	DynRpgPlugin(dll_name, instance) {
	RequestCsv();
}

DynRpg::WardrobePlugin::~WardrobePlugin() = default;

void DynRpg::WardrobePlugin::RequestCsv() {
	if (csv_loaded) {
		return;
	}
	auto* request = AsyncHandler::RequestFile("DynPlugins", "DynWardrobe.csv");
	request->SetImportantFile(true);
	csv_request = request->Bind(&WardrobePlugin::OnCsvReady, this);
	request->Start();
}

void DynRpg::WardrobePlugin::OnCsvReady(FileRequestResult*) {
	ParseCsv();
}

void DynRpg::WardrobePlugin::ParseCsv() {
	if (csv_loaded) {
		return;
	}
	csv_loaded = true;
	wardrobe.clear();

	auto is = FileFinder::Game() ? FileFinder::Game().OpenFile("DynPlugins/DynWardrobe.csv") : Filesystem_Stream::InputStream();
	if (!is) {
		Output::Warning("DynWardrobe: Could not open DynPlugins/DynWardrobe.csv");
		return;
	}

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
		assoc.equip_slot = ParseEquipSlot(cols[EQUIP_SLOT_CSV_INDEX]);
		assoc.item_anim2_id = std::atoi(ToString(Utils::TrimWhitespace(cols[ITEM_ANIM2_CSV_INDEX])).c_str());
		assoc.drawing_layer = std::atoi(ToString(Utils::TrimWhitespace(cols[DRAWING_LAYER_CSV_INDEX])).c_str());
		assoc.actor_anim2_ids = ParseIntSet(cols[ACTOR_ANIM2_CSV_INDEX]);

		if (assoc.IsValid()) {
			wardrobe.insert(std::move(assoc));
		}
	}
}

void DynRpg::WardrobePlugin::OnNewGame() {
	in_battle = false;
	actor_poses.clear();
	asset_requests.clear();
}

void DynRpg::WardrobePlugin::OnLoadGame() {
	in_battle = false;
	actor_poses.clear();
	asset_requests.clear();
}

void DynRpg::WardrobePlugin::OnFrame(Scene::SceneType scene) {
	if (in_battle) {
		if (scene != Scene::Battle) {
			in_battle = false;
			actor_poses.clear();
			asset_requests.clear();
		}
	} else if (scene == Scene::Battle) {
		in_battle = true;
		UpdateActors(false);
	}
}

bool DynRpg::WardrobePlugin::Invoke(std::string_view func, dyn_arg_list, bool& do_yield, Game_Interpreter*) {
	if (func == "dynwardrobe_update") {
		do_yield = !UpdateActors(true);
		return true;
	}
	return false;
}

bool DynRpg::WardrobePlugin::UpdateActors(bool allow_async_yield) {
	if (!csv_loaded) {
		ParseCsv();
	}

	if (wardrobe.empty() || !Main_Data::game_party) {
		actor_poses.clear();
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
			if (assoc.actor_anim2_ids.count(base_anim2_id)) {
				const int equipped_id = GetEquippedItemId(*actor, assoc.equip_slot);
				if (assoc.item_ids.count(equipped_id)) {
					collect_anim2_files(assoc.item_anim2_id);
				}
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
	if (wardrobe.empty() || !Main_Data::game_party) {
		return;
	}

	for (const Game_Actor* actor : Main_Data::game_party->GetActors()) {
		auto& poses = actor_poses[actor->GetId()];
		const int base_anim2_id = actor->GetBattleAnimationId();
		bool base_drawn = false;

		for (const auto& assoc : wardrobe) {
			if (!base_drawn && assoc.drawing_layer >= 0) {
				AppendAnim2Layers(base_anim2_id, true, poses);
				base_drawn = true;
			}

			if (assoc.actor_anim2_ids.count(base_anim2_id)) {
				const int equipped_id = GetEquippedItemId(*actor, assoc.equip_slot);
				if (assoc.item_ids.count(equipped_id)) {
					AppendAnim2Layers(assoc.item_anim2_id, false, poses);
				}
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
			// Merge consecutive BattleCharSet layers into a single 144x48 bitmap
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
