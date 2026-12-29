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
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

class Game_Actor;
class Game_Character;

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

	struct ActPalette {
		std::array<uint8_t, 256 * 3> rgb = {};
		bool loaded = false;
	};

	struct ColorMod {
		enum Mode {
			None,
			Multiply,
			Tone,
			ActPaletteFile
		};

		Mode mode = None;
		int r = 255;
		int g = 255;
		int b = 255;
		int sat = 100;
		int var_r = 0;
		int var_g = 0;
		int var_b = 0;
		std::string act_filename;
		int angle = 0;      // 0 - 360 degrees
		int offset_x = 0;   // Pixel offset X
		int offset_y = 0;   // Pixel offset Y
		int scale_x = 100;  // Percentage (100 = 100%)
		int scale_y = 100;  // Percentage (100 = 100%)

		bool HasTransform() const {
			return angle != 0 || offset_x != 0 || offset_y != 0 || scale_x != 100 || scale_y != 100;
		}

		bool IsActive() const {
			return mode != None || var_r > 0 || var_g > 0 || var_b > 0 || !act_filename.empty();
		}

		void GetEffectiveRgb(int& out_r, int& out_g, int& out_b) const;
	};

	struct Condition {
		std::set<int> actor_ids;
		int switch_id = 0;
		bool switch_value = true;
		int variable_id = 0;
		int variable_op = 0;
		int variable_value = 0;
		int state_id = 0;
		bool has_state = true;
		int hp_min = 0;
		int hp_max = 100;
		int sp_min = 0;
		int sp_max = 100;
		int defending = -1;
		int row = -1;

		bool Evaluate(const Game_Actor* actor) const;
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
		ColorMod color;
		Condition cond;

		bool IsValid() const;
		bool MatchesActorAndEquip(const Game_Actor& actor, int base_anim2_id) const;
	};

	struct CharsetAssociator {
		uint64_t uid = 0;
		std::string rule_id;
		bool enabled = true;
		std::set<int> target_ids;
		bool any_target = false;
		std::set<int> map_ids;
		std::vector<std::pair<std::string, int>> base_charsets;
		EquipSlot equip_slot = NONE_SLOT;
		std::set<int> item_ids;
		std::string layer_charset;
		int layer_index = 0;
		std::string folder = "CharSet";
		std::array<int, 4> drawing_layers = { 0, 0, 0, 0 };
		std::array<bool, 4> dir_enabled = { true, true, true, true };
		ColorMod color;
		Condition cond;

		bool IsValid() const;
		bool MatchesCharacter(const Game_Character& ch, int target_id, int map_id, const Game_Actor* lead_actor) const;
	};

	enum FaceContext {
		FACE_CTX_GAME = 0,
		FACE_CTX_ACTOR = 1,
		FACE_CTX_MESSAGE = 2,
		FACE_CTX_SAVE = 3,
		FACE_CTX_ALL = 4
	};

	struct FaceAssociator {
		uint64_t uid = 0;
		std::string rule_id;
		bool enabled = true;
		FaceContext context = FACE_CTX_GAME;
		std::vector<std::pair<std::string, int>> base_faces;
		EquipSlot equip_slot = NONE_SLOT;
		std::set<int> item_ids;
		std::string layer_faceset;
		int layer_index = 0;
		std::string folder = "FaceSet";
		int drawing_layer = 0;
		bool ignore_flip = false;
		ColorMod color;
		Condition cond;

		bool IsValid() const;
		bool MatchesFace(std::string_view face_name, int face_index, FaceContext active_ctx, const Game_Actor* actor) const;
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
	BitmapRef GetCharacterCharsetBitmap(const Game_Character& character) override;
	uint64_t GetCharacterWardrobeVersion() const override;
	bool TryDrawWardrobeFace(BitmapRef dst_contents, std::string_view face_name, int face_index, int cx, int cy, bool flip, const Game_Actor* actor, std::vector<FileRequestBinding>& out_bindings) override;

private:
	struct ActorSignature {
		int base_anim2_id = 0;
		std::array<int, 5> equipped = {};
		std::vector<uint64_t> active_uids;

		bool operator==(const ActorSignature& rhs) const;
		bool operator!=(const ActorSignature& rhs) const { return !(*this == rhs); }
	};

	struct CharsetSignature {
		int map_id = 0;
		std::string base_name;
		int base_index = 0;
		std::array<int, 5> equipped = {};
		std::vector<uint64_t> active_uids;

		bool operator==(const CharsetSignature& rhs) const;
		bool operator!=(const CharsetSignature& rhs) const { return !(*this == rhs); }
	};
	enum class ConfigKind {
		Main,
		Charset,
		Face
	};

	std::string ResolveConfigPath(std::string_view path, ConfigKind kind) const;
	bool LoadConfig(bool allow_async_yield);
	bool LoadCharsetConfig(bool allow_async_yield);
	bool LoadFaceConfig(bool allow_async_yield);
	void ParseConfigStream(Filesystem_Stream::InputStream& is, std::string_view filename, ConfigKind kind);
	void ParseBattleCsv(Filesystem_Stream::InputStream& is);
	void ParseCharsetCsv(Filesystem_Stream::InputStream& is);
	void ParseFaceCsv(Filesystem_Stream::InputStream& is);
	void ParseJson(Filesystem_Stream::InputStream& is, ConfigKind kind);
	void ParseXml(Filesystem_Stream::InputStream& is, ConfigKind kind);

	void SortRules();
	void SortCharsetRules();
	void SortFaceRules();
	void UpsertRule(Associator assoc);
	void UpsertCharsetRule(CharsetAssociator assoc);
	void UpsertFaceRule(FaceAssociator assoc);
	bool RemoveRules(dyn_arg_list args);
	bool RemoveCharsetRules(dyn_arg_list args, Game_Interpreter* interpreter);
	bool RemoveFaceRules(dyn_arg_list args);
	bool HandleSetCommand(dyn_arg_list args);
	bool HandleCharsetSetCommand(dyn_arg_list args, Game_Interpreter* interpreter);
	bool HandleFaceSetCommand(dyn_arg_list args);

	ActorSignature ComputeActorSignature(const Game_Actor& actor) const;
	bool HasActiveSignatureChanged() const;

	int GetCharacterTargetId(const Game_Character& ch) const;
	CharsetSignature ComputeCharsetSignature(const Game_Character& ch, int target_id, int map_id, const Game_Actor* lead_actor) const;
	bool HasCharsetSignatureChanged() const;

	bool UpdateActors(bool allow_async_yield);
	void BuildActorPoses();
	void AppendAnim2Layers(int anim2_id, bool is_base, const ColorMod& color_mod, std::array<PoseLayerList, num_actor_poses>& dst_poses);
	void RefreshBattleSprites();

	bool UpdateCharacters(bool allow_async_yield);
	void BuildCharacterCharsets();
	void BumpCharsetVersion();

	void CompositeFace(std::weak_ptr<Bitmap> dst_weak, std::string face_name, int face_index, int cx, int cy, bool flip, std::vector<FaceAssociator> matched) const;

	std::string default_config_file;
	std::string active_config_file;
	std::string default_charset_config_file;
	std::string active_charset_config_file;
	std::string default_face_config_file;
	std::string active_face_config_file;
	uint64_t next_uid = 1;

	const ActPalette* GetOrLoadActPalette(std::string_view filename) const;
	mutable std::unordered_map<std::string, ActPalette> act_cache;

	std::vector<Associator> wardrobe;
	std::unordered_map<int, std::array<PoseLayerList, num_actor_poses>> actor_poses;
	std::unordered_map<int, ActorSignature> last_signatures;

	std::vector<CharsetAssociator> charset_wardrobe;
	std::unordered_map<int, BitmapRef> character_bitmaps;
	std::unordered_map<int, CharsetSignature> last_charset_signatures;
	uint64_t charset_version = 1;
	int last_charset_map_id = 0;

	std::vector<FaceAssociator> face_wardrobe;

	std::vector<FileRequestBinding> asset_requests;
	std::vector<FileRequestBinding> charset_asset_requests;
	FileRequestBinding config_request;
	FileRequestBinding charset_config_request;
	FileRequestBinding face_config_request;
	bool config_loaded = false;
	static BitmapRef ApplyTransformAndColor(const Bitmap& src, const Rect& src_rect, const ColorMod& mod, bool has_key = false, uint8_t key_r = 0, uint8_t key_g = 0, uint8_t key_b = 0, const ActPalette* act = nullptr);
	bool config_load_pending = false;
	bool charset_config_loaded = false;
	bool charset_config_load_pending = false;
	bool face_config_loaded = false;
	bool face_config_load_pending = false;
	bool in_battle = false;
};

} // namespace DynRpg

#endif
