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

#ifndef EP_DYNRPG_MODE7_H
#define EP_DYNRPG_MODE7_H

#include <memory>
#include <optional>
#include <string_view>
#include <lcf/rpg/eventcommand.h>
#include <lcf/rpg/saveeventexecframe.h>
#include "game_dynrpg.h"

class Mode7Renderer;

namespace DynRpg {

class Mode7Plugin : public DynRpgPlugin {
public:
	static constexpr const char* dll_name = "DynModeSeven";

	explicit Mode7Plugin(Game_DynRpg& instance);
	~Mode7Plugin() override;

	bool Invoke(std::string_view func, dyn_arg_list args, bool& do_yield, Game_Interpreter* interpreter) override;
	void OnNewGame() override;
	void OnLoadGame() override;
	void Update() override;
	std::optional<lcf::rpg::EventCommand> OnEventCommand(const Game_Interpreter& interpreter, lcf::rpg::SaveEventExecFrame& frame) override;

private:
	std::unique_ptr<Mode7Renderer> renderer;
};

} // namespace DynRpg

#endif
