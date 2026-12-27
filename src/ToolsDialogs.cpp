// SC4MCP - the open dialogs of the game: list them and press their buttons.
//
// From the 1.1.641 executable:
// - cIGZWinMgr::DoModalWin (0x009DBDA3) sets WinFlag_Modal on a window while it waits for the player. Its message
//   loop (0x009DA84F) still runs the tick services, so queued jobs also run while a modal dialog is open.
// - The window manager has no getter for the open dialogs, so the window tree is searched from the main window.
// - A dialog that is not modal is a window frame (cIGZWinGen) with a button that has a caption. The buttons of the
//   permanent panels have only a picture.
// - GZWinClickButton (0x005C7B62) posts a left mouse down and up to the middle of the button. press_dialog_button does
//   the same, but it does not need an ID: the OK button of the "Saving Disabled" box has none in its UI script.
#include "ToolsCommon.h"
#include "McpLog.h"

#include "cIGZString.h"
#include "cIGZWin.h"
#include "cIGZWinBtn.h"
#include "cIGZWinGen.h"
#include "cIGZWinMgr.h"
#include "cRZAutoRefCount.h"
#include "cRZRect.h"
#include "GZServPtrs.h"

#include <algorithm>
#include <chrono>
#include <thread>

using nlohmann::json;
using namespace ToolsCommon;

namespace
{
	struct Button { cIGZWin* window; uint32_t id; std::string caption; bool enabled; };

	struct Dialog
	{
		cIGZWin* window;
		bool modal;
		std::vector<std::pair<int32_t, std::string>> texts; // screen y, caption
		std::vector<Button> buttons;
	};

	struct Search { std::vector<Dialog> dialogs; bool inDialog = false; };

	std::string Caption(cIGZWin* window)
	{
		const cIGZString* caption = window->GetCaption();
		return caption ? caption->ToChar() : std::string();
	}

	// Window enumeration callback: collects the visible texts and buttons below a dialog (context).
	bool AddControls(cIGZWin*, uint32_t, void* child, void* context)
	{
		cIGZWin* window = static_cast<cIGZWin*>(child);
		if (!window->IsVisible() || window->GetFlag(cIGZWin::WinFlag_Modal)) return true;
		Dialog& dialog = *static_cast<Dialog*>(context);
		const std::string caption = Caption(window);
		cRZAutoRefCount<cIGZWinBtn> button;
		if (window->QueryInterface(GZIID_cIGZWinBtn, button.AsPPVoid()))
		{
			dialog.buttons.push_back({ window, window->GetID(), caption, window->IsEnabled() });
			return true;
		}
		if (!caption.empty())
		{
			cRZRect area;
			window->GetAreaAbsolute(area);
			dialog.texts.push_back({ area.nY, caption });
		}
		window->EnumChildren(GZIID_cIGZWin, AddControls, context);
		return true;
	}

	// Window enumeration callback: collects the dialogs in a Search (context).
	bool AddDialogs(cIGZWin*, uint32_t, void* child, void* context)
	{
		cIGZWin* window = static_cast<cIGZWin*>(child);
		Search& search = *static_cast<Search*>(context);
		const bool modal = window->GetFlag(cIGZWin::WinFlag_Modal);
		if (!modal && !window->IsVisible()) return true;
		const bool wasInDialog = search.inDialog;
		cRZAutoRefCount<cIGZWinGen> frame;
		if (modal || (!search.inDialog && window->QueryInterface(GZIID_cIGZWinGen, frame.AsPPVoid())))
		{
			Dialog dialog{ window, modal };
			window->EnumChildren(GZIID_cIGZWin, AddControls, &dialog);
			std::stable_sort(dialog.texts.begin(), dialog.texts.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
			if (modal || std::any_of(dialog.buttons.begin(), dialog.buttons.end(), [](const Button& b) { return b.caption.find_first_not_of(' ') != std::string::npos; }))
			{
				search.dialogs.push_back(std::move(dialog));
				search.inDialog = true;
			}
		}
		window->EnumChildren(GZIID_cIGZWin, AddDialogs, context);
		search.inDialog = wasInDialog;
		return true;
	}

	std::vector<Dialog> FindDialogs()
	{
		Search search;
		cIGZWinMgrPtr windows;
		cIGZWin* main = windows ? windows->GetMainWindow() : nullptr;
		if (main) main->EnumChildren(GZIID_cIGZWin, AddDialogs, &search);
		// The window tree does not have the modal dialog first, but the player must answer it first.
		std::stable_partition(search.dialogs.begin(), search.dialogs.end(), [](const Dialog& d) { return d.modal; });
		return search.dialogs;
	}

	// The game draws the title of most dialogs as a text, so the topmost text is the title when the window has none.
	json Describe(const Dialog& dialog)
	{
		std::string title = Caption(dialog.window);
		json text = json::array(), buttons = json::array();
		for (const auto& [y, line] : dialog.texts)
		{
			if (title.empty()) title = line;
			else if (line != title) text.push_back(line);
		}
		for (const Button& button : dialog.buttons) buttons.push_back(json{ {"id", Hex(button.id)}, {"caption", button.caption}, {"enabled", button.enabled} });
		return json{ {"id", Hex(dialog.window->GetID())}, {"title", title}, {"modal", dialog.modal}, {"text", text}, {"buttons", buttons} };
	}

	json ListDialogs()
	{
		json list = json::array();
		for (const Dialog& dialog : FindDialogs()) list.push_back(Describe(dialog));
		return json{ {"count", list.size()}, {"dialogs", list} };
	}

	// ------------------------------------------------------------------------------------------------- press

	bool Matches(const Button& button, const json& which)
	{
		if (which.is_string() && !button.caption.empty() && Lower(button.caption) == Lower(which.get<std::string>())) return true;
		try { return ParseId(which) == button.id; }
		catch (const std::exception&) { return false; } // a caption
	}

	// Finds the dialog and the button. On success it fills target and returns the preview.
	json PlanPress(const json& arguments, cIGZWin*& target)
	{
		const uint32_t id = ParseId(arguments.at("dialog"));
		const std::vector<Dialog> dialogs = FindDialogs();
		const auto dialog = std::find_if(dialogs.begin(), dialogs.end(), [id](const Dialog& d) { return d.window->GetID() == id; });
		if (dialog == dialogs.end()) return Error("No open dialog has the ID " + Hex(id) + " (list_dialogs lists them).");
		const json& which = arguments.at("button");
		const auto matches = [&which](const Button& b) { return Matches(b, which); };
		const auto button = std::find_if(dialog->buttons.begin(), dialog->buttons.end(), matches);
		if (button == dialog->buttons.end()) return Error("The dialog has no such button (list_dialogs lists them).");
		if (std::count_if(dialog->buttons.begin(), dialog->buttons.end(), matches) > 1) return Error("More than one button matches: give the caption instead of the ID, or the ID instead of the caption.");
		if (!button->enabled) return Error("The button is disabled.");
		target = button->window;
		return json{ {"action", "press_dialog_button"}, {"dialog", Hex(id)}, {"title", Describe(*dialog)["title"]}, {"button", Hex(button->id)}, {"caption", button->caption} };
	}

	json PreviewPress(const json& arguments)
	{
		cIGZWin* target = nullptr;
		return PlanPress(arguments, target);
	}

	json Press(const json& arguments)
	{
		cIGZWin* target = nullptr;
		json plan = PlanPress(arguments, target);
		if (plan.contains("error")) return plan;
		cIGZWinMgrPtr windows;
		const uint32_t x = static_cast<uint32_t>(target->GetW() / 2), y = static_cast<uint32_t>(target->GetH() / 2);
		windows->PostMessageToTarget(target, cIGZWin::tWinProcMessageTypes::MouseDownL, x, y, 0);
		windows->PostMessageToTarget(target, cIGZWin::tWinProcMessageTypes::MouseUpL, x, y, 0);
		McpLog::Write("press_dialog_button: dialog %s, button %s", plan["dialog"].get<std::string>().c_str(), plan["button"].get<std::string>().c_str());
		plan["pressed"] = true;
		return plan;
	}

	// The game handles the click on its next frames: waits until the dialog is gone, and reports what is open then.
	void AddResult(json& pressed)
	{
		bool closed = false;
		json now;
		for (int wait = 0; wait < 10 && !closed; ++wait)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			bool readError = false;
			now = OnGameThread(ListDialogs, readError);
			if (readError)
			{
				pressed["note"] = "The button was pressed, but the game does not answer yet (it may save or load). Call list_dialogs later.";
				return;
			}
			closed = std::none_of(now["dialogs"].begin(), now["dialogs"].end(), [&pressed](const json& d) { return d["id"] == pressed["dialog"]; });
		}
		pressed["closed"] = closed;
		pressed["open_dialogs"] = now["dialogs"];
	}
}

namespace ToolsCommon
{
	json ModalDialogs()
	{
		json list = json::array();
		for (const Dialog& dialog : FindDialogs())
		{
			if (dialog.modal) list.push_back(Describe(dialog));
		}
		return list;
	}

	void AddDialogTools(std::vector<ToolDef>& tools)
	{
		tools.push_back({ "list_dialogs",
			"The open dialogs of the game, the modal ones first: window ID, title, text, buttons (ID, caption, enabled) and whether the dialog is modal. A modal dialog stops the game time until the player answers it. The text of advisor and news dialogs is HTML and may be missing here: take_snapshot shows it. Works in the region view too.",
			Schema(json::object()), Permission::Read, GameThread([](const json&) { return ListDialogs(); }) });

		const Handler press = Guarded(PreviewPress, Press,
			[](const json& p) { return "Press \"" + (p["caption"] == "" ? p["button"] : p["caption"]).get<std::string>() + "\" in the dialog \"" + p["title"].get<std::string>() + "\"?"; });
		tools.push_back({ "press_dialog_button",
			"Presses a button of an open dialog, as a mouse click does: dialog is the window ID from list_dialogs, button is the ID or the caption. The button without a caption and with ID 0x42B7C353 is the X of the title bar. Reports whether the dialog closed and which dialogs are open afterwards. Read the dialog first: a button can quit without saving, spend money or delete a city. Asks for confirmation; dry_run=true only previews.",
			Schema({ {"dialog", {{"type", "string"}, {"description", "Window ID from list_dialogs, e.g. \"0xAA8DEF97\"."}}},
				{"button", {{"type", "string"}, {"description", "Button ID or caption, e.g. \"OK\"."}}},
				{"dry_run", {{"type", "boolean"}, {"description", "Only describe the change, do not apply it."}}},
				{"confirm", {{"type", "boolean"}, {"description", "Apply without asking (the user has already agreed)."}}} }, json::array({ "dialog", "button" })), Permission::Control,
			[press](const json& arguments, bool& isError, const Tools::Context& context) -> json
			{
				json result = press(arguments, isError, context);
				if (!isError && result.contains("pressed")) AddResult(result);
				return result;
			} });
	}
}
