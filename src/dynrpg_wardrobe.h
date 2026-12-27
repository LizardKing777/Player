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
#include <cstdint>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

class Game_Actor;

namespace DynRpg {

class WardrobePlugin : public DynRpgPlugin {
public:
	enum EquipSlot {
		INVALID_SLOT,
		NONE_SLOT,
		ACCESSORY_SLOT,
		ARMOR_SLOT,
		HELMET_SLOT,
		WEAPON_SLOT,
		SHIELD_SLOT
	};

	struct Condition {
		std::set<int> actor_ids;
		int switch_id = 0;
		bool switch_value = true;
		int variable_id = 0;
		int variable_op = 0; // 0:==, 1:>=, 2:<=, 3:>, 4:<, 5:!=
		int variable_value = 0;
		int state_id = 0;
		bool has_state = true;
		int hp_min = 0;
		int hp_max = 100;
		int sp_min = 0;
		int sp_max = 100;
		int defending = -1; // -1: ignore, 0: false, 1: true
		int row = -1;       // -1: ignore, 0: front, 1: back

		bool Evaluate(const Game_Actor& actor) const;
	};

	struct Associator {
		uint64_t uid = 0;
		std::string rule_id;
		bool enabled = true;
		int drawing_layer = 0;
		EquipSlot equip_slot = INVALID_SLOT;
		int item_anim2_id = -1;
		std::set<int> actor_anim2_ids;
		bool any_actor_anim2 = false;
		std::set<int> item_ids;
		Condition cond;

		bool IsValid() const;
		bool MatchesActorAndEquip(const Game_Actor& actor, int base_anim2_id) const;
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
	struct ActorSignature {
		int base_anim2_id = 0;
		std::array<int, 5> equipped = {};
		std::vector<uint64_t> active_uids;

		bool operator==(const ActorSignature& rhs) const;
		bool operator!=(const ActorSignature& rhs) const { return !(*this == rhs); }
	};

	std::string ResolveConfigPath(std::string_view path) const;
	bool LoadConfig(bool allow_async_yield);
	void ParseConfigStream(Filesystem_Stream::InputStream& is, std::string_view filename);
	void ParseCsv(Filesystem_Stream::InputStream& is);
	void ParseJson(Filesystem_Stream::InputStream& is);
	void ParseXml(Filesystem_Stream::InputStream& is);

	void SortRules();
	void UpsertRule(Associator assoc);
	bool RemoveRules(dyn_arg_list args);
	bool HandleSetCommand(dyn_arg_list args);

	ActorSignature ComputeActorSignature(const Game_Actor& actor) const;
	bool HasActiveSignatureChanged() const;

	bool UpdateActors(bool allow_async_yield);
	void BuildActorPoses();
	void AppendAnim2Layers(int anim2_id, bool is_base, std::array<PoseLayerList, num_actor_poses>& dst_poses);
	void RefreshBattleSprites();

	std::string default_config_file;
	std::string active_config_file;
	uint64_t next_uid = 1;

	std::vector<Associator> wardrobe;
	std::unordered_map<int, std::array<PoseLayerList, num_actor_poses>> actor_poses;
	std::unordered_map<int, ActorSignature> last_signatures;

	std::vector<FileRequestBinding> asset_requests;
	FileRequestBinding config_request;
	bool config_loaded = false;
	bool config_load_pending = false;
	bool in_battle = false;
};

} // namespace DynRpg

#endif
