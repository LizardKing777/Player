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

// Ported from DynRPG Mode 7 Plugin v1.00 by Kazesui.

#include "dynrpg_mode7.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <lcf/inireader.h>
#include <lcf/rpg/eventcommand.h>
#include <lcf/rpg/eventpage.h>
#include <lcf/rpg/saveeventexecframe.h>

#include "async_handler.h"
#include "bitmap.h"
#include "cache.h"
#include "drawable.h"
#include "drawable_mgr.h"
#include "filefinder.h"
#include "game_character.h"
#include "game_event.h"
#include "game_map.h"
#include "game_pictures.h"
#include "game_player.h"
#include "game_variables.h"
#include "main_data.h"
#include "map_data.h"
#include "output.h"
#include "player.h"
#include "rect.h"
#include "scene.h"
#include "sprite_picture.h"
#include "utils.h"

namespace {
	constexpr float kEps = 0.001f;
	constexpr float kDegToRad = 0.0174532925f;

	bool ParseBoolParam(std::string_view arg) {
		if (arg.empty()) {
			return false;
		}
		if (arg[0] == 't' || arg[0] == 'T' || arg[0] == 'y' || arg[0] == 'Y') {
			return true;
		}
		// Handle numeric strings ("1", "0", etc.) without the original DLL's bug
		char* end = nullptr;
		long val = std::strtol(std::string(arg).c_str(), &end, 10);
		if (end != arg.data() && *end == '\0') {
			return val != 0;
		}
		return false;
	}

	BitmapRef LoadImageFromGameRoot(std::string_view filename, bool transparent = true) {
		const std::string name = DynRpg::StripImageExtension(ToString(filename));
		if (name.empty()) {
			return {};
		}

		FileRequestAsync* req = AsyncHandler::RequestFile(name);
		req->Start();

		auto stream = FileFinder::OpenImage(".", name);
		if (!stream) {
			Output::Warning("DynModeSeven: Could not load '{}'", filename);
			return {};
		}

		return Bitmap::Create(std::move(stream), transparent);
	}

	struct Sprite7 {
		std::string filename;
		uint16_t frame_cnt = 0;
		uint16_t angles = 1;
		uint16_t animas = 1;
		uint16_t mode = 0;
		int off_x = 0;
		int off_y = 0;
		bool f = true;
	};

	struct Event7 {
		// 0 = hero, > 0 = map event ID (avoids dangling pointers on vector reallocation)
		int event_id = 0;
		std::shared_ptr<Sprite7> sprite;
		float screen_x = 0.0f;
		float screen_y = 0.0f;
		int width = 24;
		int height = 32;
		float size_x = 0.0f;
		float size_y = 0.0f;
		bool valid = false;
	};
}

class Mode7Renderer : public Drawable {
public:
	Mode7Renderer() : Drawable(Priority_PictureOld, Drawable::Flags::Global) {
		if (DrawableMgr::GetLocalListPtr()) {
			DrawableMgr::Register(this);
		}

		if (auto is = FileFinder::Game() ? FileFinder::Game().OpenFile("DynRPG.ini") : Filesystem_Stream::InputStream()) {
			lcf::INIReader ini(is);
			bugfix = ini.GetBoolean(DynRpg::Mode7Plugin::dll_name, "Bugfix", false);
		}
	}

	~Mode7Renderer() override = default;

	std::weak_ptr<Scene> map_scene;
	bool IsRendering() const { return render_mode7; }
	float GetAngle() const { return t_angle; }

	void SetRendering(bool enabled) {
		render_mode7 = enabled;
		UpdateVisibility();
	}

	void SetWrapping(bool enabled) { wrapping = enabled; }
	void SetUsingBackground(bool enabled) { using_background = enabled; }
	void SetPictureId(int id) { mod7_id = id; }
	void SetTextureScale(float scale) {
		scale_x = scale;
		scale_y = scale;
	}
	void SetZValue(float z) { space_z = z; }
	void SetHorizon(int new_horscan, int new_horizon) {
		horscan = new_horscan;
		horizon = new_horizon;
	}
	void SetRotationalOffset(float offset) { rot_off = offset; }

	void RotateTo(float angle) {
		while (angle < 0.0f) {
			angle += 360.0f;
		}
		while (angle > 360.0f) {
			angle -= 360.0f;
		}
		t_angle = angle;
	}

	void MoveForward(float d) {
		// Original DLL passed t_angle (degrees) straight to cos/sin (radians)
		const float rad = bugfix ? t_angle * kDegToRad : t_angle;
		cx += d * std::cos(rad);
		cy += d * std::sin(rad);
	}

	void LoadMapToTexture() {
		// Do NOT call Unload() here: preserve render_mode7, background, boundary, and sprites
		chip.reset();
		texture.reset();

		const auto chipset_name = Game_Map::GetChipsetName();
		if (!chipset_name.empty()) {
			FileRequestAsync* req = AsyncHandler::RequestFile("ChipSet", chipset_name);
			req->Start();
			chip = Cache::Chipset(chipset_name);
		}

		if (!chip) {
			Output::Warning("DynModeSeven: Could not load chipset '{}'", chipset_name);
			return;
		}

		map_width = Game_Map::GetTilesX();
		map_height = Game_Map::GetTilesY();
		pwidth = map_width * TILE_SIZE;
		pheight = map_height * TILE_SIZE;

		if (pwidth <= 0 || pheight <= 0) {
			return;
		}

		texture = Bitmap::Create(pwidth, pheight, true);
		// Fill opaque black so transparent mask pixels in tiles don't reveal the picture behind
		texture->Fill(Color(0, 0, 0, 255));

		const auto& lower_layer = Game_Map::GetMapDataDown();
		const auto& upper_layer = Game_Map::GetMapDataUp();
		const auto lower_subs = Game_Map::GetTilesLayer(0);
		const auto upper_subs = Game_Map::GetTilesLayer(1);

		// Lower layer
		for (int j = 0; j < map_height; ++j) {
			for (int i = 0; i < map_width; ++i) {
				int idx = lower_layer[i + j * map_width];
				if (idx < BLOCK_E) {
					DrawAutoTile(idx, TILE_SIZE * i, TILE_SIZE * j);
				} else {
					int sub_idx = idx - BLOCK_E;
					if (sub_idx >= 0 && sub_idx < static_cast<int>(lower_subs.size())) {
						sub_idx = lower_subs[sub_idx];
					}
					const int src_x = TILE_SIZE * (sub_idx % 6 + 6 * (sub_idx / 96) + 12);
					const int src_y = TILE_SIZE * ((sub_idx % 96) / 6);
					texture->Blit(TILE_SIZE * i, TILE_SIZE * j, *chip, Rect(src_x, src_y, TILE_SIZE, TILE_SIZE), Opacity::Opaque());
				}
			}
		}

		// Upper layer
		for (int j = 0; j < map_height; ++j) {
			for (int i = 0; i < map_width; ++i) {
				int idx = upper_layer[i + j * map_width];
				if (idx >= BLOCK_F) {
					int sub_idx = idx - BLOCK_F;
					if (sub_idx >= 0 && sub_idx < static_cast<int>(upper_subs.size())) {
						sub_idx = upper_subs[sub_idx];
					}
					// Offset by 48 matches original (tile - 0x26e0) and TilemapLayer layout
					const int tile = sub_idx + 48;
					const int src_x = TILE_SIZE * (tile % 6 + 6 * (tile / 96) + 18);
					const int src_y = TILE_SIZE * ((tile % 96) / 6);
					texture->Blit(TILE_SIZE * i, TILE_SIZE * j, *chip, Rect(src_x, src_y, TILE_SIZE, TILE_SIZE), Opacity::Opaque());
				}
			}
		}

		LoadEvents();
		is_loaded = true;
		UpdateVisibility();
	}

	void SetBoundaryTexture(int tx, int ty) {
		if (!texture) {
			return;
		}
		boundary = Bitmap::Create(TILE_SIZE, TILE_SIZE, true);
		boundary->Clear();
		boundary->Blit(0, 0, *texture, Rect(tx * TILE_SIZE, ty * TILE_SIZE, TILE_SIZE, TILE_SIZE), Opacity::Opaque());
	}

	void SetBackground(const std::string& filename) {
		// Original addBackground() leaves useMaskColor = false so palette index 0 stays opaque
		background = LoadImageFromGameRoot(filename, false);
		if (background && background->GetWidth() > 0) {
			bg_size = background->GetWidth();
			delta_bg = static_cast<float>(bg_size) / 360.0f;
		} else {
			bg_size = -1;
			delta_bg = -1.0f;
		}
	}

	void AddSprite(const std::string& tag, const std::string& file, int width, int height, int angles, int frames, int event_id, int off_x = 0, int off_y = 0) {
		if (charsets.find(file) == charsets.end()) {
			auto img = LoadImageFromGameRoot(file);
			if (!img) {
				return;
			}
			charsets[file] = std::move(img);
		}

		auto item = std::make_shared<Sprite7>();
		item->filename = file;
		item->off_x = off_x;
		item->off_y = off_y;
		item->angles = static_cast<uint16_t>(std::max(1, angles));
		item->animas = static_cast<uint16_t>(std::max(1, frames));
		item->f = true;

		if (angles == 1) {
			item->mode = (frames == 1) ? 0 : 1;
		} else {
			item->mode = (frames == 1) ? 2 : 3;
		}

		sprites[tag] = item;

		for (auto& ev : events) {
			if (ev.event_id == event_id) {
				ev.sprite = item;
				ev.width = width;
				ev.height = height;
				return;
			}
		}

		Event7 new_event;
		new_event.event_id = event_id;
		new_event.sprite = item;
		new_event.width = width;
		new_event.height = height;
		events.push_back(std::move(new_event));
	}

	void ChangeHeroSprite(const std::string& file, int width, int height, int angles) {
		if (charsets.find(file) == charsets.end()) {
			auto img = LoadImageFromGameRoot(file);
			if (!img) {
				return;
			}
			charsets[file] = std::move(img);
		}

		Event7* hero_entry = nullptr;
		for (auto& ev : events) {
			if (ev.event_id == 0) {
				hero_entry = &ev;
				break;
			}
		}

		if (!hero_entry) {
			Event7 new_hero;
			new_hero.event_id = 0;
			events.insert(events.begin(), std::move(new_hero));
			hero_entry = &events.front();
		}

		if (!hero_entry->sprite) {
			auto item = std::make_shared<Sprite7>();
			item->filename = file;
			item->angles = static_cast<uint16_t>(std::max(1, angles));
			item->mode = 2;
			item->f = true;
			hero_entry->sprite = std::move(item);
		} else {
			hero_entry->sprite->filename = file;
			hero_entry->sprite->angles = static_cast<uint16_t>(std::max(1, angles));
		}

		hero_entry->width = width;
		hero_entry->height = height;
	}

	void Unload() {
		sprites.clear();
		events.clear();
		charsets.clear();
		chip.reset();
		texture.reset();
		boundary.reset();
		background.reset();
		frame_bitmap.reset();

		map_width = 0;
		map_height = 0;
		pwidth = 0;
		pheight = 0;
		bg_size = -1;
		delta_bg = -1.0f;
		is_loaded = false;
		render_mode7 = false;
		SetVisible(false);
	}

	void UpdateVisibility() {
		if (Scene::instance && Scene::instance->type == Scene::Map) {
			map_scene = Scene::instance;
		}

		auto scene = map_scene.lock();
		if (!scene || DrawableMgr::GetLocalListPtr() != &scene->GetDrawableList()) {
			SetVisible(false);
			return;
		}

		if (!render_mode7 || !is_loaded || !texture) {
			SetVisible(false);
			return;
		}

		const Game_Pictures::Picture* pic = Main_Data::game_pictures->GetPicturePtr(mod7_id);
		if (!pic || !pic->Exists() || !pic->sprite) {
			SetVisible(false);
			return;
		}

		// Sprite_Picture::OnPictureShow spaces Z by pic_id * 10 to leave room for DynRPG overlays
		SetZ(pic->sprite->GetZ() + 1);
		SetVisible(true);
	}

	void Draw(Bitmap& dst) override {
		auto scene = map_scene.lock();
		if (!scene || DrawableMgr::GetLocalListPtr() != &scene->GetDrawableList()) {
			return;
		}

		if (!render_mode7 || !is_loaded || !texture || !Main_Data::game_player) {
			return;
		}

		if (!frame_bitmap) {
			frame_bitmap = Bitmap::Create(MENU_WIDTH, MENU_HEIGHT, true);
		}

		const float sin_val = std::sin(t_angle * kDegToRad);
		const float cos_val = std::cos(t_angle * kDegToRad);

		DrawMode7(sin_val, cos_val);
		DrawObjects(sin_val, cos_val);

		dst.Blit(Player::menu_offset_x, Player::menu_offset_y, *frame_bitmap, frame_bitmap->GetRect(), Opacity::Opaque());
	}

private:
	void LoadEvents() {
		events.clear();

		Event7 hero;
		hero.event_id = 0;
		hero.width = 24;
		hero.height = 32;
		events.push_back(std::move(hero));

		const auto& map_events = Game_Map::GetEvents();
		for (auto it = map_events.rbegin(); it != map_events.rend(); ++it) {
			Event7 ev;
			ev.event_id = it->GetId();
			ev.width = 24;
			ev.height = 32;
			events.push_back(std::move(ev));
		}
	}

	Game_Character* GetCharacterForEntry(const Event7& entry) const {
		if (entry.event_id == 0) {
			return Main_Data::game_player.get();
		}
		return Game_Map::GetEvent(entry.event_id);
	}

	void BlitTile(int dx, int dy, int sx, int sy, int w, int h) {
		texture->Blit(dx, dy, *chip, Rect(sx, sy, w, h), Opacity::Opaque());
	}

	void DrawAutoTile(int id, int x, int y, int z = 0) {
		int offx = z * 16;
		int offy = 0;

		switch (id / 1000) {
			case 1:
				offx += 48;
				[[fallthrough]];
			case 0:
			case 2: {
				if (id < 2000) {
					offy = 80;
					BlitTile(x, y, 0, 64, 16, 16);
				} else {
					offy = 96;
					BlitTile(x, y, 0, 112, 16, 16);
				}
				id %= 1000;
				const int p_id = id % 50;
				if (p_id <= 0xf) {
					if (p_id & 0x1) BlitTile(x + 0, y + 0, offx + 0, 48, 8, 8);
					if (p_id & 0x2) BlitTile(x + 8, y + 0, offx + 8, 48, 8, 8);
					if (p_id & 0x4) BlitTile(x + 8, y + 8, offx + 8, 56, 8, 8);
					if (p_id & 0x8) BlitTile(x + 0, y + 8, offx + 0, 56, 8, 8);
				} else if (p_id < 0x20) {
					switch (p_id & 0xc) {
						case 0x0:
							BlitTile(x + 0, y + 0, offx + 0, 16, 8, 16);
							if (p_id & 0x1) BlitTile(x + 8, y + 0, offx + 8, 48, 8, 8);
							if (p_id & 0x2) BlitTile(x + 8, y + 8, offx + 8, 56, 8, 8);
							break;
						case 0x4:
							BlitTile(x + 0, y + 0, offx + 0, 32, 16, 8);
							if (p_id & 0x1) BlitTile(x + 8, y + 8, offx + 8, 56, 8, 8);
							if (p_id & 0x2) BlitTile(x + 0, y + 8, offx + 0, 56, 8, 8);
							break;
						case 0x8:
							BlitTile(x + 8, y + 0, offx + 8, 16, 8, 16);
							if (p_id & 0x1) BlitTile(x + 0, y + 8, offx + 0, 56, 8, 8);
							if (p_id & 0x2) BlitTile(x + 0, y + 0, offx + 0, 48, 8, 8);
							break;
						case 0xc:
							BlitTile(x + 0, y + 8, offx + 0, 40, 16, 8);
							if (p_id & 0x1) BlitTile(x + 0, y + 0, offx + 0, 48, 8, 8);
							if (p_id & 0x2) BlitTile(x + 8, y + 0, offx + 8, 48, 8, 8);
							break;
					}
				}
				if (id > 0x31) {
					const int b_id = id / 50;
					if (b_id & 0x1) BlitTile(x + 0, y + 0, 0, offy + 0, 8, 8);
					if (b_id & 0x2) BlitTile(x + 8, y + 0, 8, offy + 0, 8, 8);
					if (b_id & 0x4) BlitTile(x + 0, y + 8, 0, offy + 8, 8, 8);
					if (b_id & 0x8) BlitTile(x + 8, y + 8, 8, offy + 8, 8, 8);
				}
				if (p_id > 0x1f) {
					switch (p_id) {
						case 32:
							BlitTile(x + 0, y + 0, offx + 0, 16, 16, 16);
							break;
						case 33:
							BlitTile(x + 0, y + 0, offx + 0, 32, 16, 16);
							break;
						case 34:
							BlitTile(x + 0, y + 0, offx + 0, 0, 8, 8);
							BlitTile(x + 0, y + 8, offx + 0, 24, 8, 8);
							BlitTile(x + 8, y + 0, offx + 8, 32, 8, 8);
							break;
						case 35:
							BlitTile(x + 0, y + 0, offx + 0, 0, 8, 8);
							BlitTile(x + 0, y + 8, offx + 0, 24, 8, 8);
							BlitTile(x + 8, y + 0, offx + 8, 32, 8, 8);
							BlitTile(x + 8, y + 8, offx + 8, 56, 8, 8);
							break;
						case 36:
							BlitTile(x + 8, y + 0, offx + 8, 0, 8, 8);
							BlitTile(x + 8, y + 8, offx + 8, 24, 8, 8);
							BlitTile(x + 0, y + 0, offx + 0, 32, 8, 8);
							break;
						case 37:
							BlitTile(x + 8, y + 0, offx + 8, 0, 8, 8);
							BlitTile(x + 8, y + 8, offx + 8, 24, 8, 8);
							BlitTile(x + 0, y + 0, offx + 0, 32, 8, 8);
							BlitTile(x + 0, y + 8, offx + 0, 56, 8, 8);
							break;
						case 38:
							BlitTile(x + 8, y + 8, offx + 8, 8, 8, 8);
							BlitTile(x + 8, y + 0, offx + 8, 16, 8, 8);
							BlitTile(x + 0, y + 8, offx + 0, 40, 8, 8);
							break;
						case 39:
							BlitTile(x + 8, y + 8, offx + 8, 8, 8, 8);
							BlitTile(x + 8, y + 0, offx + 8, 16, 8, 8);
							BlitTile(x + 0, y + 8, offx + 0, 40, 8, 8);
							BlitTile(x + 0, y + 0, offx + 0, 48, 8, 8);
							break;
						case 40:
							BlitTile(x + 0, y + 8, offx + 0, 8, 8, 8);
							BlitTile(x + 0, y + 0, offx + 0, 16, 8, 8);
							BlitTile(x + 8, y + 8, offx + 8, 40, 8, 8);
							break;
						case 41:
							BlitTile(x + 0, y + 8, offx + 0, 8, 8, 8);
							BlitTile(x + 0, y + 0, offx + 0, 16, 8, 8);
							BlitTile(x + 8, y + 8, offx + 8, 40, 8, 8);
							BlitTile(x + 8, y + 0, offx + 8, 48, 8, 8);
							break;
						case 42:
							BlitTile(x + 0, y + 0, offx + 0, 0, 16, 8);
							BlitTile(x + 0, y + 8, offx + 0, 24, 16, 8);
							break;
						case 43:
							BlitTile(x + 0, y + 0, offx + 0, 0, 8, 16);
							BlitTile(x + 8, y + 0, offx + 8, 32, 8, 16);
							break;
						case 44:
							BlitTile(x + 0, y + 8, offx + 0, 8, 16, 8);
							BlitTile(x + 0, y + 0, offx + 0, 16, 16, 8);
							break;
						case 45:
							BlitTile(x + 8, y + 0, offx + 8, 0, 8, 16);
							BlitTile(x + 0, y + 0, offx + 0, 32, 8, 16);
							break;
						case 46:
							BlitTile(x + 0, y + 0, offx + 0, 0, 16, 16);
							break;
						default:
							Output::Warning("DynModeSeven: Invalid AB autotile sub-ID {}", p_id);
							break;
					}
				}
				break;
			}
			case 3: {
				offx += 16 * ((id - 3000) / 50) + 48;
				BlitTile(x, y, offx, 64, 16, 16);
				break;
			}
			case 4: {
				offx = 96 * (id / 4200) + 48 * ((id / 50) & 1);
				offy = 64 * (((id - 3800) / 100) & 3);
				id %= 50;
				BlitTile(x, y, offx + 16, offy + 32, 16, 16);

				if (!(id & 0x30)) {
					if (id & 0x1) BlitTile(x + 0, y + 0, offx + 32, offy + 0, 8, 8);
					if (id & 0x2) BlitTile(x + 8, y + 0, offx + 40, offy + 0, 8, 8);
					if (id & 0x4) BlitTile(x + 8, y + 8, offx + 40, offy + 8, 8, 8);
					if (id & 0x8) BlitTile(x + 0, y + 8, offx + 32, offy + 8, 8, 8);
				} else if (id & 0x10) {
					switch (id & 0xc) {
						case 0x0:
							BlitTile(x + 0, y + 0, offx + 0, offy + 32, 8, 16);
							if (id & 0x1) BlitTile(x + 8, y + 0, offx + 40, offy + 0, 8, 8);
							if (id & 0x2) BlitTile(x + 8, y + 8, offx + 40, offy + 8, 8, 8);
							break;
						case 0x4:
							BlitTile(x + 0, y + 0, offx + 16, offy + 16, 16, 8);
							if (id & 0x1) BlitTile(x + 8, y + 8, offx + 40, offy + 8, 8, 8);
							if (id & 0x2) BlitTile(x + 0, y + 8, offx + 32, offy + 8, 8, 8);
							break;
						case 0x8:
							BlitTile(x + 8, y + 0, offx + 40, offy + 32, 8, 16);
							if (id & 0x1) BlitTile(x + 0, y + 8, offx + 32, offy + 8, 8, 8);
							if (id & 0x2) BlitTile(x + 0, y + 0, offx + 32, offy + 0, 8, 8);
							break;
						case 0xc:
							BlitTile(x + 0, y + 8, offx + 16, offy + 56, 16, 8);
							if (id & 0x1) BlitTile(x + 0, y + 0, offx + 32, offy + 0, 8, 8);
							if (id & 0x2) BlitTile(x + 8, y + 0, offx + 40, offy + 0, 8, 8);
							break;
					}
				} else {
					switch (id) {
						case 32:
							BlitTile(x + 0, y + 0, offx + 0, offy + 32, 8, 16);
							BlitTile(x + 8, y + 0, offx + 40, offy + 32, 8, 16);
							break;
						case 33:
							BlitTile(x + 0, y + 0, offx + 16, offy + 16, 16, 8);
							BlitTile(x + 0, y + 8, offx + 16, offy + 56, 16, 8);
							break;
						case 34:
							BlitTile(x + 0, y + 0, offx + 0, offy + 16, 16, 16);
							break;
						case 35:
							BlitTile(x + 0, y + 0, offx + 0, offy + 16, 16, 16);
							BlitTile(x + 8, y + 8, offx + 40, offy + 8, 8, 8);
							break;
						case 36:
							BlitTile(x + 0, y + 0, offx + 32, offy + 16, 16, 16);
							break;
						case 37:
							BlitTile(x + 0, y + 0, offx + 32, offy + 16, 16, 16);
							BlitTile(x + 0, y + 8, offx + 32, offy + 8, 8, 8);
							break;
						case 38:
							BlitTile(x + 0, y + 0, offx + 32, offy + 48, 16, 16);
							break;
						case 39:
							BlitTile(x + 0, y + 0, offx + 32, offy + 48, 16, 16);
							BlitTile(x + 0, y + 0, offx + 32, offy + 0, 8, 8);
							break;
						case 40:
							BlitTile(x + 0, y + 0, offx + 0, offy + 48, 16, 16);
							break;
						case 41:
							BlitTile(x + 0, y + 0, offx + 0, offy + 48, 16, 16);
							BlitTile(x + 8, y + 0, offx + 40, offy + 0, 8, 8);
							break;
						case 42:
							BlitTile(x + 0, y + 0, offx + 0, offy + 16, 8, 8);
							BlitTile(x + 8, y + 0, offx + 40, offy + 16, 8, 8);
							BlitTile(x + 0, y + 8, offx + 0, offy + 24, 8, 8);
							BlitTile(x + 8, y + 8, offx + 40, offy + 24, 8, 8);
							break;
						case 43:
							BlitTile(x + 0, y + 0, offx + 0, offy + 16, 8, 8);
							BlitTile(x + 8, y + 0, offx + 8, offy + 16, 8, 8);
							BlitTile(x + 0, y + 8, offx + 0, offy + 56, 8, 8);
							BlitTile(x + 8, y + 8, offx + 8, offy + 56, 8, 8);
							break;
						case 44:
							BlitTile(x + 0, y + 0, offx + 0, offy + 48, 8, 8);
							BlitTile(x + 8, y + 0, offx + 40, offy + 48, 8, 8);
							BlitTile(x + 0, y + 8, offx + 0, offy + 56, 8, 8);
							BlitTile(x + 8, y + 8, offx + 40, offy + 56, 8, 8);
							break;
						case 45:
							BlitTile(x + 0, y + 0, offx + 32, offy + 16, 8, 8);
							BlitTile(x + 8, y + 0, offx + 40, offy + 16, 8, 8);
							BlitTile(x + 0, y + 8, offx + 32, offy + 56, 8, 8);
							BlitTile(x + 8, y + 8, offx + 40, offy + 56, 8, 8);
							break;
						case 46:
							BlitTile(x + 0, y + 0, offx + 0, offy + 16, 8, 8);
							BlitTile(x + 8, y + 0, offx + 40, offy + 16, 8, 8);
							BlitTile(x + 0, y + 8, offx + 0, offy + 56, 8, 8);
							BlitTile(x + 8, y + 8, offx + 40, offy + 56, 8, 8);
							break;
					}
				}
				break;
			}
		}
	}

	void DrawMode7(float sin_val, float cos_val) {
		auto* hero = Main_Data::game_player.get();
		if (!flying) {
			cx = static_cast<float>(hero->GetScreenX() + Game_Map::GetDisplayX() / 16);
			cy = static_cast<float>(hero->GetScreenY() + Game_Map::GetDisplayY() / 16);
		}

		const int sky_end = std::clamp(horscan, 0, MENU_HEIGHT);
		const int mask_x = pwidth - 1;
		const int mask_y = pheight - 1;

		auto* dst_pixels = static_cast<uint32_t*>(frame_bitmap->pixels());
		const int dst_stride = frame_bitmap->pitch() / static_cast<int>(sizeof(uint32_t));
		const auto* tex_pixels = static_cast<const uint32_t*>(texture->pixels());
		const int tex_stride = texture->pitch() / static_cast<int>(sizeof(uint32_t));

		const uint32_t black_pixel = Bitmap::pixel_format.rgba_to_uint32_t(0, 0, 0, 255);

		if (!using_background) {
			// Leave sky area transparent when background drawing is disabled
			for (int screen_y = 0; screen_y < sky_end; ++screen_y) {
				std::fill_n(dst_pixels + screen_y * dst_stride, MENU_WIDTH, 0);
			}
		} else if (background && bg_size > 0) {
			const auto* bg_pixels = static_cast<const uint32_t*>(background->pixels());
			const int bg_stride = background->pitch() / static_cast<int>(sizeof(uint32_t));
			const int bg_height = background->GetHeight();
			const int angle_offset = static_cast<int>(t_angle * delta_bg);
			const uint32_t alpha_mask = Bitmap::pixel_format.a.mask;

			for (int screen_y = 0; screen_y < sky_end; ++screen_y) {
				uint32_t* scanline = dst_pixels + screen_y * dst_stride;
				if (screen_y >= bg_height) {
					std::fill_n(scanline, MENU_WIDTH, black_pixel);
					continue;
				}
				const uint32_t* bg_row = bg_pixels + screen_y * bg_stride;
				for (int screen_x = 0; screen_x < MENU_WIDTH; ++screen_x) {
					int bg_x = (screen_x + angle_offset) % bg_size;
					if (bg_x < 0) {
						bg_x += bg_size;
					}
					scanline[screen_x] = bg_row[bg_x] | alpha_mask;
				}
			}
		} else {
			for (int screen_y = 0; screen_y < sky_end; ++screen_y) {
				std::fill_n(dst_pixels + screen_y * dst_stride, MENU_WIDTH, black_pixel);
			}
		}

		if (mask_x <= 0 || mask_y <= 0) {
			return;
		}

		const uint32_t* bnd_pixels = boundary ? static_cast<const uint32_t*>(boundary->pixels()) : nullptr;
		const int bnd_stride = boundary ? boundary->pitch() / static_cast<int>(sizeof(uint32_t)) : 0;

		for (int screen_y = sky_end; screen_y < MENU_HEIGHT; ++screen_y) {
			uint32_t* scanline = dst_pixels + screen_y * dst_stride;
			const float denom = static_cast<float>(screen_y + horizon);
			if (denom == 0.0f) {
				std::fill_n(scanline, MENU_WIDTH, black_pixel);
				continue;
			}

			const float distance = space_z * scale_y / denom;
			const float horizontal_scale = distance / scale_x;

			const float line_dx = -sin_val * horizontal_scale;
			const float line_dy = cos_val * horizontal_scale;

			float space_x = cx + (distance - rot_off) * cos_val - 160.0f * line_dx;
			float space_y = cy + (distance - rot_off) * sin_val - 160.0f * line_dy - 6.0f;

			if (wrapping) {
				for (int screen_x = 0; screen_x < MENU_WIDTH; ++screen_x) {
					int tmp_x = static_cast<int>(space_x) % mask_x;
					int tmp_y = static_cast<int>(space_y) % mask_y;
					if (tmp_x < 0) {
						tmp_x += mask_x;
					}
					if (tmp_y < 0) {
						tmp_y += mask_y;
					}
					scanline[screen_x] = tex_pixels[tmp_x + tmp_y * tex_stride];
					space_x += line_dx;
					space_y += line_dy;
				}
			} else {
				for (int screen_x = 0; screen_x < MENU_WIDTH; ++screen_x) {
					if (space_x < 0.0f || space_x >= mask_x || space_y < 0.0f || space_y >= mask_y) {
						if (bnd_pixels) {
							const int bx = static_cast<int>(space_x) & 0xf;
							const int by = static_cast<int>(space_y) & 0xf;
							scanline[screen_x] = bnd_pixels[bx + by * bnd_stride];
						} else {
							scanline[screen_x] = black_pixel;
						}
					} else {
						const int tx = static_cast<int>(space_x) % mask_x;
						const int ty = static_cast<int>(space_y) % mask_y;
						scanline[screen_x] = tex_pixels[tx + ty * tex_stride];
					}
					space_x += line_dx;
					space_y += line_dy;
				}
			}
		}
	}

	void DrawObjects(float sin_val, float cos_val) {
		constexpr float obj_scale_x = 120.0f;
		constexpr float obj_scale_y = 120.0f;

		auto* hero = Main_Data::game_player.get();
		const float hero_sx = static_cast<float>(hero->GetScreenX());
		const float hero_sy = static_cast<float>(hero->GetScreenY());
		const float ref_x = static_cast<float>(Game_Map::GetDisplayX() / 16);
		const float ref_y = static_cast<float>(Game_Map::GetDisplayY() / 16);

		for (auto& entry : events) {
			Game_Character* ev = GetCharacterForEntry(entry);
			if (!ev) {
				entry.valid = false;
				continue;
			}
			entry.valid = true;

			float ofx = 0.0f;
			float ofy = 0.0f;
			if (entry.sprite) {
				ofx = static_cast<float>(entry.sprite->off_x);
				ofy = static_cast<float>(entry.sprite->off_y);
			}

			// Wrapping fix for looping maps
			const float ev_sx = static_cast<float>(ev->GetScreenX());
			const float ev_sy = static_cast<float>(ev->GetScreenY());
			const float scrnx = (ev_sx - hero_sx > 0.0f && ev->GetX() - hero->GetX() < 0) ? ev_sx - pwidth : ev_sx;
			const float scrny = (ev_sy - hero_sy > 0.0f && ev->GetY() - hero->GetY() < 0) ? ev_sy - pheight : ev_sy;

			const float obj_x = scrnx + ref_x - cx + rot_off * cos_val + obj_off_x + ofx;
			const float obj_y = scrny + ref_y - cy + rot_off * sin_val + obj_off_y + ofy;

			const float space_x = obj_x * cos_val + obj_y * sin_val + kEps;
			const float space_y = -obj_x * sin_val + obj_y * cos_val + kEps;

			if (space_x <= 0.0f) {
				entry.valid = false;
				continue;
			}

			entry.screen_x = 160.0f + (scale_x / space_x) * space_y;
			entry.screen_y = (space_z * scale_y) / space_x - horizon;

			entry.size_y = entry.height * obj_scale_y / space_x;
			entry.size_x = entry.width * obj_scale_x / space_x;
		}

		// Insertion sort back-to-front by screen_y
		std::stable_sort(events.begin(), events.end(), [](const Event7& a, const Event7& b) {
			return a.screen_y < b.screen_y;
		});

		size_t k = 0;
		while (k < events.size() && events[k].screen_y < horscan + 1) {
			++k;
		}

		for (; k < events.size(); ++k) {
			const Event7& q = events[k];
			if (!q.valid) {
				continue;
			}
			if (q.screen_y >= 350.0f) {
				break;
			}

			Game_Character* ev = GetCharacterForEntry(q);
			if (!ev) {
				continue;
			}

			const int dst_w = static_cast<int>(q.size_x);
			const int dst_h = static_cast<int>(q.size_y);
			if (dst_w <= 0 || dst_h <= 0) {
				continue;
			}

			if (q.sprite) {
				auto it = charsets.find(q.sprite->filename);
				if (it == charsets.end() || !it->second) {
					continue;
				}
				const BitmapRef& sprite_bmp = it->second;

				switch (q.sprite->mode) {
					case 0: {
						// No animation, no rotation
						const Rect dst_rect(
							static_cast<int>(q.screen_x - q.size_x / 2.0f),
							static_cast<int>(q.screen_y - q.size_y),
							dst_w, dst_h);
						frame_bitmap->StretchBlit(dst_rect, *sprite_bmp, sprite_bmp->GetRect(), Opacity::Opaque());
						break;
					}
					case 2: {
						// No animation, rotation
						const int src_angle_base = q.sprite->f ? 2 + q.sprite->angles * ev->GetFacing() : 2;
						int slice = static_cast<int>((q.sprite->angles * (630.0f - t_angle) + 90.0f * src_angle_base) / 360.0f) % q.sprite->angles;
						if (slice < 0) {
							slice += q.sprite->angles;
						}
						const int src_x = q.width * slice;
						const Rect src_rect(src_x, 0, q.width, sprite_bmp->GetHeight());
						const Rect dst_rect(
							static_cast<int>(q.screen_x - q.size_x / 2.0f),
							static_cast<int>(q.screen_y - q.size_y),
							dst_w, dst_h);
						frame_bitmap->StretchBlit(dst_rect, *sprite_bmp, src_rect, Opacity::Opaque());
						break;
					}
					default:
						// Modes 1 and 3 are unimplemented in the original plugin
						break;
				}
			} else if (ev->GetSpriteName().empty()) {
				// Tile event
				if (!chip) {
					continue;
				}
				const int id = ev->GetTileId();
				const int src_x = 96 * (id / 48) + 16 * (id % 6) + 288;
				const int src_y = 16 * (((id + 48) % 96) / 6);
				const Rect dst_rect(
					static_cast<int>(q.screen_x - q.size_x / 2.0f),
					static_cast<int>(q.screen_y - q.size_y),
					dst_w, dst_h);
				frame_bitmap->StretchBlit(dst_rect, *chip, Rect(src_x, src_y, TILE_SIZE, TILE_SIZE), Opacity::Opaque());
			} else {
				// Standard RPG Maker charset
				const std::string name = ToString(ev->GetSpriteName());
				auto it = charsets.find(name);
				if (it == charsets.end()) {
					FileRequestAsync* req = AsyncHandler::RequestFile("CharSet", name);
					req->SetGraphicFile(true);
					req->Start();
					it = charsets.emplace(name, Cache::Charset(name)).first;
				}
				const BitmapRef& sprite_bmp = it->second;
				if (!sprite_bmp) {
					continue;
				}

				const int char_id = ev->GetSpriteIndex();
				int src_x = (char_id & 3) * 72;
				int src_y = (char_id / 4) * 128;

				int step = ev->GetAnimFrame();
				if (step >= lcf::rpg::EventPage::Frame_middle2) {
					step = lcf::rpg::EventPage::Frame_middle;
				}
				src_x += 24 * step;
				src_y += 32 * ((ev->GetFacing() - (static_cast<int>(t_angle) + 135) / 90 + 4) & 0x3);

				const Rect dst_rect(
					static_cast<int>(q.screen_x - q.size_x / 2.0f),
					static_cast<int>(q.screen_y - q.size_y),
					dst_w, dst_h);
				frame_bitmap->StretchBlit(dst_rect, *sprite_bmp, Rect(src_x, src_y, 24, 32), Opacity::Opaque());
			}
		}
	}

	BitmapRef chip;
	BitmapRef texture;
	BitmapRef boundary;
	BitmapRef background;
	BitmapRef frame_bitmap;

	std::map<std::string, BitmapRef> charsets;
	std::map<std::string, std::shared_ptr<Sprite7>> sprites;
	std::vector<Event7> events;

	int map_width = 0;
	int map_height = 0;
	int pwidth = 0;
	int pheight = 0;

	float space_z = 90.0f;
	int horscan = 50;
	int horizon = 25;
	float scale_x = 260.0f;
	float scale_y = 260.0f;
	float t_angle = 270.0f;

	float rot_off = 100.0f;
	int obj_off_x = 0;
	int obj_off_y = 0;
	int mod7_id = 1;

	int bg_size = -1;
	float delta_bg = -1.0f;

	float cx = 160.0f;
	float cy = 120.0f;

	bool flying = false;
	bool wrapping = false;
	bool is_loaded = false;
	bool render_mode7 = false;
	bool using_background = true;
	bool bugfix = false;
};

DynRpg::Mode7Plugin::Mode7Plugin(Game_DynRpg& instance) :
	DynRpgPlugin(dll_name, instance),
	renderer(std::make_unique<Mode7Renderer>()) {
}

DynRpg::Mode7Plugin::~Mode7Plugin() = default;

bool DynRpg::Mode7Plugin::Invoke(std::string_view func, dyn_arg_list args, bool& /*do_yield*/,
	Game_Interpreter* /*interpreter*/) {
	bool okay = false;

	if (func == "rotate_to") {
		auto angle = DynRpg::ParseArg<float>(func, args, 0, &okay);
		if (!okay) {
			return true;
		}
		renderer->RotateTo(angle);
		return true;
	}
	if (func == "rotate_right_by") {
		auto delta = DynRpg::ParseArg<float>(func, args, 0, &okay);
		if (!okay) {
			return true;
		}
		renderer->RotateTo(renderer->GetAngle() + delta);
		return true;
	}
	if (func == "rotate_left_by") {
		auto delta = DynRpg::ParseArg<float>(func, args, 0, &okay);
		if (!okay) {
			return true;
		}
		renderer->RotateTo(renderer->GetAngle() - delta);
		return true;
	}
	if (func == "move_forward") {
		auto dist = DynRpg::ParseArg<float>(func, args, 0, &okay);
		if (!okay) {
			return true;
		}
		renderer->MoveForward(dist);
		return true;
	}
	if (func == "set_move_mode") {
		// Commented out / unimplemented in the original plugin
		return true;
	}
	if (func == "change_hero_sprite") {
		auto [file, width, height, angles] = DynRpg::ParseArgs<std::string, int, int, int>(func, args, &okay);
		if (!okay) {
			return true;
		}
		renderer->ChangeHeroSprite(file, width, height, angles);
		return true;
	}
	if (func == "add_sprite") {
		if (args.size() <= 7) {
			auto [tag, file, width, height, angles, frames, id] = DynRpg::ParseArgs<std::string, std::string, int, int, int, int, int>(func, args, &okay);
			if (!okay) {
				return true;
			}
			renderer->AddSprite(tag, file, width, height, angles, frames, id);
		} else {
			auto [tag, file, width, height, angles, frames, id, off_x, off_y] = DynRpg::ParseArgs<std::string, std::string, int, int, int, int, int, int, int>(func, args, &okay);
			if (!okay) {
				return true;
			}
			renderer->AddSprite(tag, file, width, height, angles, frames, id, off_x, off_y);
		}
		return true;
	}
	if (func == "set_background") {
		auto filename = DynRpg::ParseArg<std::string>(func, args, 0, &okay);
		if (!okay) {
			return true;
		}
		renderer->SetBackground(filename);
		return true;
	}
	if (func == "swap_tile") {
		// Not implemented in the original plugin
		return true;
	}
	if (func == "load_map_to_texture") {
		renderer->LoadMapToTexture();
		return true;
	}
	if (func == "set_boundary_texture") {
		if (args.size() == 2) {
			auto [x, y] = DynRpg::ParseArgs<int, int>(func, args, &okay);
			if (okay) {
				renderer->SetBoundaryTexture(x, y);
			}
		}
		return true;
	}
	if (func == "set_texture_scale") {
		auto scale = DynRpg::ParseArg<float>(func, args, 0, &okay);
		if (!okay) {
			return true;
		}
		renderer->SetTextureScale(scale);
		return true;
	}
	if (func == "set_z_value") {
		auto z = DynRpg::ParseArg<float>(func, args, 0, &okay);
		if (!okay) {
			return true;
		}
		renderer->SetZValue(z);
		return true;
	}
	if (func == "set_horizon") {
		auto [horscan, horizon] = DynRpg::ParseArgs<int, int>(func, args, &okay);
		if (!okay) {
			return true;
		}
		renderer->SetHorizon(horscan, horizon);
		return true;
	}
	if (func == "set_rotational_offset") {
		auto offset = DynRpg::ParseArg<float>(func, args, 0, &okay);
		if (!okay) {
			return true;
		}
		renderer->SetRotationalOffset(offset);
		return true;
	}
	if (func == "set_wrapping") {
		auto val = DynRpg::ParseArg<std::string>(func, args, 0, &okay);
		if (!okay) {
			return true;
		}
		renderer->SetWrapping(ParseBoolParam(val));
		return true;
	}
	if (func == "set_mode7_picture_id") {
		auto id = DynRpg::ParseArg<int>(func, args, 0, &okay);
		if (!okay) {
			return true;
		}
		renderer->SetPictureId(id);
		return true;
	}
	if (func == "init_mode7") {
		auto val = DynRpg::ParseArg<std::string>(func, args, 0, &okay);
		if (!okay) {
			return true;
		}
		renderer->SetRendering(ParseBoolParam(val));
		return true;
	}
	if (func == "load_boundary_texture") {
		// Not implemented in the original plugin
		return true;
	}
	if (func == "is_mode7_rendering") {
		auto var_id = DynRpg::ParseArg<int>(func, args, 0, &okay);
		if (!okay) {
			return true;
		}
		Main_Data::game_variables->Set(var_id, renderer->IsRendering() ? 1 : 0);
		return true;
	}
	if (func == "usingbackground") {
		auto val = DynRpg::ParseArg<std::string>(func, args, 0, &okay);
		if (!okay) {
			return true;
		}
		renderer->SetUsingBackground(ParseBoolParam(val));
		return true;
	}
	if (func == "unload_mode_seven") {
		renderer->Unload();
		return true;
	}

	return false;
}

void DynRpg::Mode7Plugin::OnNewGame() {
	renderer->Unload();
}

void DynRpg::Mode7Plugin::OnLoadGame() {
	renderer->Unload();
}

void DynRpg::Mode7Plugin::Update() {
	renderer->UpdateVisibility();
}

std::optional<lcf::rpg::EventCommand> DynRpg::Mode7Plugin::OnEventCommand(
	const Game_Interpreter& /*interpreter*/, lcf::rpg::SaveEventExecFrame& frame) {
	using Cmd = lcf::rpg::EventCommand::Code;
	const auto code = static_cast<Cmd>(frame.commands[frame.current_command].code);
	if (code == Cmd::Teleport || code == Cmd::RecallToLocation) {
		renderer->Unload();
	}
	return std::nullopt;
}
