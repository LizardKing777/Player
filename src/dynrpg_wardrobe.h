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

// Headers

#ifndef EP_DYNRPG_WARDROBE_H
#define EP_DYNRPG_WARDROBE_H

#include "bitmap.h"
#include "game_dynrpg.h"
#include "async_handler.h"
#include <array>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace DynRpg {

class WardrobePlugin : public DynRpgPlugin {
public:
	enum EquipSlot {
		INVALID_SLOT,
		ACCESSORY_SLOT,
		ARMOR_SLOT,
		HELMET_SLOT,
		WEAPON_SLOT,
		SHIELD_SLOT
	};

	struct Associator {
		int drawing_layer = 0;
		EquipSlot equip_slot = INVALID_SLOT;
		int item_anim2_id = -1;
		std::set<int> actor_anim2_ids;
		std::set<int> item_ids;

		bool operator==(const Associator& rhs) const;
		bool operator<(const Associator& rhs) const;
		bool IsValid() const;
	};

	using PoseLayer = DynRpg::WardrobePoseLayer;
	using PoseLayerList = std::vector<PoseLayer>;

	static constexpr char dll_name[] = "DynWardrobe";
	static constexpr int pose_width = 144;
	static constexpr int pose_height = 48;
	static constexpr int num_actor_poses = 32;

	explicit WardrobePlugin(Game_DynRpg& instance);
	~WardrobePlugin() override;

	void OnNewGame() override;
	void OnLoadGame() override;
	void OnFrame(Scene::SceneType scene) override;
	bool Invoke(std::string_view func, dyn_arg_list args, bool& do_yield, Game_Interpreter* interpreter) override;
	const PoseLayerList* GetActorPoseLayers(int actor_id, int pose_index) const override;

private:
	void RequestCsv();
	void OnCsvReady(FileRequestResult* result);
	void ParseCsv();
	bool UpdateActors(bool allow_async_yield);
	void BuildActorPoses();
	void AppendAnim2Layers(int anim2_id, bool is_base, std::array<PoseLayerList, num_actor_poses>& dst_poses);
	void RefreshBattleSprites();

	std::set<Associator> wardrobe;
	std::unordered_map<int, std::array<PoseLayerList, num_actor_poses>> actor_poses;
	std::vector<FileRequestBinding> asset_requests;
	FileRequestBinding csv_request;
	bool csv_loaded = false;
	bool in_battle = false;
};

} // namespace DynRpg

#endif
