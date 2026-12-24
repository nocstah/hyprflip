#include "AccentColor.hpp"
#include "Controller.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <lua.hpp>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace {
HANDLE handle = nullptr;
std::unique_ptr<Hyprflip::Controller> controller;
SP<IPC::Socket1::SCommand> command;
constexpr size_t MAX_LUA_ARG = 512;
constexpr size_t MAX_IPC_COMMAND = 16384;

std::string_view checkLuaText(lua_State *L, int index, size_t maxLen, bool allowSpaces) {
    size_t len = 0;
    const char *raw = luaL_checklstring(L, index, &len);
    if (len > maxLen || std::memchr(raw, '\0', len) != nullptr)
        luaL_error(L, "invalid argument");
    const std::string_view view(raw, len);
    for (unsigned char c : view) {
        if (c < 32 || c == 127 || (!allowSpaces && (c == ' ' || c == '\t')))
            luaL_error(L, "invalid argument");
    }
    return view;
}

std::string_view optLuaText(lua_State *L, int index, const char *fallback, size_t maxLen, bool allowSpaces) {
    if (lua_isnoneornil(L, index))
        return fallback;
    return checkLuaText(L, index, maxLen, allowSpaces);
}

int invoke(lua_State *L, std::string_view action) {
    if (!controller) {
        lua_pushboolean(L, false);
        lua_pushliteral(L, "Hyprflip is not loaded.");
        return 2;
    }
    try {
        auto result = controller->action(std::string(action));
        controller->notify(result);
        lua_pushboolean(L, result.ok);
        lua_pushlstring(L, result.message.data(), result.message.size());
        return 2;
    } catch (const std::exception &err) {
        lua_pushboolean(L, false);
        const std::string_view msg = err.what();
        lua_pushlstring(L, msg.data(), msg.size());
        return 2;
    } catch (...) {
        lua_pushboolean(L, false);
        lua_pushliteral(L, "Hyprflip internal error.");
        return 2;
    }
}
int mark(lua_State *L) { return invoke(L, "mark"); }
int pick(lua_State *L) {
    const auto arg = optLuaText(L, 1, "", 128, true);
    if (arg.empty())
        return invoke(L, "pick");
    std::string cmd = "pick ";
    cmd.append(arg);
    return invoke(L, cmd);
}
int cardFlip(lua_State *L) {
    const auto id = luaL_checkinteger(L, 1);
    if (id <= 0)
        return luaL_error(L, "card id must be positive");
    return invoke(L, "card " + std::to_string(id) + " flip");
}
int cardFace(lua_State *L) {
    const auto id = luaL_checkinteger(L, 1);
    if (id <= 0)
        return luaL_error(L, "card id must be positive");
    if (lua_type(L, 2) == LUA_TSTRING) {
        const auto target = checkLuaText(L, 2, 16, false);
        if (target != "front" && target != "back" && target != "cover")
            return luaL_error(L, "card_face target must be front, back, cover or a face number");
        std::string cmd = "card " + std::to_string(id) + " face ";
        cmd.append(target);
        return invoke(L, cmd);
    }
    const auto face = luaL_checkinteger(L, 2);
    if (face <= 0)
        return luaL_error(L, "face number must be positive");
    return invoke(L, "card " + std::to_string(id) + " face " + std::to_string(face));
}
int pair(lua_State *L) { return invoke(L, "pair"); }
int card(lua_State *L) { return invoke(L, "card"); }
int flip(lua_State *L) { return invoke(L, "flip"); }
int peek(lua_State *L) { return invoke(L, "peek"); }
int face(lua_State *L) {
    // A face by its number among the card's own, or "cover".
    if (lua_type(L, 1) == LUA_TSTRING && checkLuaText(L, 1, 16, false) == "cover")
        return invoke(L, "face cover");
    return invoke(L, "face " + std::to_string(luaL_checkinteger(L, 1)));
}
int endPeek(lua_State *L) { return invoke(L, "peek end"); }
int preview(lua_State *L) {
    const auto mode = checkLuaText(L, 1, 32, false);
    std::string cmd = "preview ";
    cmd.append(mode);
    return invoke(L, cmd);
}
int unpair(lua_State *L) { return invoke(L, "unpair"); }
int cancel(lua_State *L) { return invoke(L, "cancel"); }
int finish(lua_State *L) { return invoke(L, "finish"); }
int attach(lua_State *L) {
    const auto axis = optLuaText(L, 1, "horizontal", 32, false);
    std::string cmd = "attach ";
    cmd.append(axis);
    return invoke(L, cmd);
}
int release(lua_State *L) { return invoke(L, "release"); }
int workspace(lua_State *L) {
    const auto destination = luaL_checkinteger(L, 1);
    if (!lua_isnoneornil(L, 2))
        luaL_checktype(L, 2, LUA_TBOOLEAN);
    const bool follow = lua_isnoneornil(L, 2) || lua_toboolean(L, 2);
    return invoke(L, "workspace " + std::to_string(destination) + (follow ? "" : " silent"));
}
int move(lua_State *L) {
    const auto dir = checkLuaText(L, 1, 16, false);
    std::string cmd = "move ";
    cmd.append(dir);
    return invoke(L, cmd);
}
int unfold(lua_State *L) { return invoke(L, "unfold"); }
int floating(lua_State *L) { return invoke(L, "floating"); }
int fullscreen(lua_State *L) { return invoke(L, "fullscreen"); }
int layout(lua_State *L) {
    const auto op = checkLuaText(L, 1, 32, false);
    std::string cmd = "layout ";
    cmd.append(op);
    return invoke(L, cmd);
}
int arrange(lua_State *L) {
    const auto arg = checkLuaText(L, 1, MAX_LUA_ARG, true);
    std::string cmd = "arrange ";
    cmd.append(arg);
    return invoke(L, cmd);
}
int replace(lua_State *L) {
    const auto arg = checkLuaText(L, 1, MAX_LUA_ARG, true);
    std::string cmd = "replace ";
    cmd.append(arg);
    return invoke(L, cmd);
}
int otherSide(lua_State *L) {
    const auto target = optLuaText(L, 1, "", 64, false);
    if (target.empty())
        return invoke(L, "other_side");
    std::string cmd = "other_side ";
    cmd.append(target);
    return invoke(L, cmd);
}
int faceSize(lua_State *L) {
    try {
        lua_pushinteger(L, controller ? static_cast<lua_Integer>(controller->faceSize()) : 0);
    } catch (...) {
        lua_pushinteger(L, 0);
    }
    return 1;
}
int inContainer(lua_State *L) {
    try {
        lua_pushboolean(L, controller && controller->inContainer());
    } catch (...) {
        lua_pushboolean(L, false);
    }
    return 1;
}
int protectsWorkspace(lua_State *L) {
    const auto workspace = luaL_checkinteger(L, 1);
    try {
        lua_pushboolean(L, controller && workspace > 0 && workspace <= INT32_MAX &&
                               controller->protectsWorkspace(static_cast<uint32_t>(workspace)));
    } catch (...) {
        lua_pushboolean(L, false);
    }
    return 1;
}
int cardBox(lua_State *L) {
    const auto window = checkLuaText(L, 1, 64, false);
    try {
        const auto box = controller ? controller->cardBox(std::string(window)) : std::nullopt;
        if (!box) {
            lua_pushnil(L);
            return 1;
        }
        for (const double value : {box->x, box->y, box->w, box->h})
            lua_pushnumber(L, value);
        return 4;
    } catch (...) {
        lua_pushnil(L);
        return 1;
    }
}
int cardOf(lua_State *L) {
    const auto window = optLuaText(L, 1, "", 64, false);
    try {
        const auto card = controller ? controller->cardOf(std::string(window)) : std::nullopt;
        if (!card) {
            lua_pushnil(L);
            return 1;
        }
        lua_pushinteger(L, static_cast<lua_Integer>(card->first));
        lua_pushinteger(L, static_cast<lua_Integer>(card->second));
        return 2;
    } catch (...) {
        lua_pushnil(L);
        return 1;
    }
}
int cardPlace(lua_State *L) {
    const auto window = checkLuaText(L, 1, 64, false);
    const double x = luaL_checknumber(L, 2), y = luaL_checknumber(L, 3), w = luaL_checknumber(L, 4),
                 h = luaL_checknumber(L, 5);
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h) || w < 1 || h < 1) {
        lua_pushboolean(L, false);
        return 1;
    }
    try {
        lua_pushboolean(L, controller && controller->placeCard(std::string(window), CBox{x, y, w, h}));
    } catch (...) {
        lua_pushboolean(L, false);
    }
    return 1;
}
int chillBlocked(lua_State *L) {
    const auto workspace = luaL_checkinteger(L, 1);
    try {
        lua_pushboolean(L, controller && workspace > 0 && workspace <= INT32_MAX &&
                               controller->blocksChill(static_cast<uint32_t>(workspace)));
    } catch (...) {
        lua_pushboolean(L, false);
    }
    return 1;
}
int adopt(lua_State *L) {
    const auto front = checkLuaText(L, 1, 64, false);
    const auto back = checkLuaText(L, 2, 64, false);
    std::string cmd = "adopt ";
    cmd.append(front);
    cmd += ' ';
    cmd.append(back);
    return invoke(L, cmd);
}
int status(lua_State *L) {
    try {
        auto value = controller ? controller->status() : std::string("{}");
        lua_pushlstring(L, value.data(), value.size());
    } catch (...) {
        lua_pushliteral(L, "{}");
    }
    return 1;
}
template <class T> auto config(SP<T> value) {
    if (!HyprlandAPI::addConfigValueV2(handle, value))
        throw std::runtime_error("Hyprflip: could not register config");
    return value;
}
} // namespace

APICALL EXPORT std::string PLUGIN_API_VERSION() { return HYPRLAND_API_VERSION; }
APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE h) {
    handle = h;
    try {
        if (std::string_view(__hyprland_api_get_hash()) != std::string_view(__hyprland_api_get_client_hash()))
            throw std::runtime_error("Hyprflip ABI mismatch. Rebuild against the running Hyprland and its compiler.");
        using namespace Config::Values;
        Hyprflip::Settings settings;
        settings.duration = config(makeConfigValue<Int>("plugin:hyprflip:duration_ms",
                                                        "Full flip duration in milliseconds (zero switches instantly)",
                                                        420, SIntValueOptions{.min = 0, .max = 2000}));
        settings.enabled = config(makeConfigValue<Bool>("plugin:hyprflip:enabled", "Animate flips", true));
        settings.transition = config(makeConfigValue<String>(
            "plugin:hyprflip:transition", "Card transition: flip, vertical, slide, fade, dissolve, portal or instant",
            "flip", SStringValueOptions{.validator = [](const std::string &value) -> std::expected<void, std::string> {
                if (Hyprflip::transition(value))
                    return {};
                return std::unexpected("Choose flip, vertical, slide, fade, dissolve, portal or instant");
            }}));
        settings.nearbyCard = config(makeConfigValue<Bool>(
            "plugin:hyprflip:nearby_card",
            "Card keys from a window in no card act on the one card shown on its workspace", true));
        settings.switcher = config(makeConfigValue<Bool>(
            "plugin:hyprflip:switcher",
            "Hold the flip key on a card with three or more faces to pick a face; a tap goes back to the last face",
            true));
        settings.switcherDelay = config(makeConfigValue<Int>(
            "plugin:hyprflip:switcher_delay_ms", "How long the flip key is held before the face switcher shows", 200,
            SIntValueOptions{.min = 0, .max = 1000}));
        settings.swipeFingers =
            config(makeConfigValue<Int>("plugin:hyprflip:swipe_fingers",
                                        "Fingers for the sideways swipe that slides a card's faces; 0 turns it off", 3,
                                        SIntValueOptions{.min = 0, .max = 5}));
        settings.notifications = config(
            makeConfigValue<Bool>("plugin:hyprflip:notifications", "Show pairing and error notifications", true));
        settings.desktopNotifications = config(makeConfigValue<Bool>(
            "plugin:hyprflip:desktop_notifications",
            "Show messages as desktop notifications (notify-send) instead of Hyprland's bar", true));
        settings.cardFrame = config(
            makeConfigValue<Bool>("plugin:hyprflip:card_frame", "Card frame header (currently disabled)", false));
        settings.cardGap =
            config(makeConfigValue<Int>("plugin:hyprflip:card_gap", "Space between card apps; -1 follows desktop gaps",
                                        -1, SIntValueOptions{.min = -1, .max = 128}));
        settings.accentRing = config(
            makeConfigValue<Bool>("plugin:hyprflip:accent_ring", "Accent-colored ring around every card", false));
        settings.accentColor = config(makeConfigValue<String>(
            "plugin:hyprflip:accent_color", "Accent ring color as #RRGGBB; empty follows the active border", "",
            SStringValueOptions{.validator = [](const std::string &value) -> std::expected<void, std::string> {
                if (value.empty() || Hyprflip::parseAccent(value))
                    return {};
                return std::unexpected("Use a color like #F78DBB");
            }}));
        settings.fullscreenDivider = config(makeConfigValue<Int>(
            "plugin:hyprflip:fullscreen_divider", "Divider width between apps of a fullscreen card; 0 lets them touch",
            2, SIntValueOptions{.min = 0, .max = 16}));
        settings.dividerColor = config(makeConfigValue<String>(
            "plugin:hyprflip:divider_color",
            "Fullscreen divider color as #RRGGBB; empty follows accent_color, then the active border", "",
            SStringValueOptions{.validator = [](const std::string &value) -> std::expected<void, std::string> {
                if (value.empty() || Hyprflip::parseAccent(value))
                    return {};
                return std::unexpected("Use a color like #F78DBB");
            }}));
        settings.dragToAdd = config(
            makeConfigValue<Bool>("plugin:hyprflip:drag_to_add", "Drop an outside app onto a card's add target", true));
        settings.perspective =
            config(makeConfigValue<Float>("plugin:hyprflip:perspective", "Perspective camera distance", 5.F,
                                          SFloatValueOptions{.min = 2.F, .max = 8.F}));
        settings.retreat = config(makeConfigValue<Float>("plugin:hyprflip:retreat", "Retreat at the edge of the turn",
                                                         .02F, SFloatValueOptions{.min = 0.F, .max = .2F}));
        controller = std::make_unique<Hyprflip::Controller>(handle, std::move(settings));
        for (const auto &[name, fn] : {std::pair<const char *, PLUGIN_LUA_FN>{"mark", mark},
                                       {"pick", pick},
                                       {"card_flip", cardFlip},
                                       {"card_face", cardFace},
                                       {"pair", pair},
                                       {"card", card},
                                       {"flip", flip},
                                       {"peek", peek},
                                       {"face", face},
                                       {"end_peek", endPeek},
                                       {"preview", preview},
                                       {"unpair", unpair},
                                       {"cancel", cancel},
                                       {"finish", finish},
                                       {"attach", attach},
                                       {"release", release},
                                       {"workspace", workspace},
                                       {"move", move},
                                       {"unfold", unfold},
                                       {"floating", floating},
                                       {"fullscreen", fullscreen},
                                       {"layout", layout},
                                       {"arrange", arrange},
                                       {"replace", replace},
                                       {"other_side", otherSide},
                                       {"in_container", inContainer},
                                       {"face_size", faceSize},
                                       {"protects_workspace", protectsWorkspace},
                                       {"card_box", cardBox},
                                       {"card_of", cardOf},
                                       {"chill_blocked", chillBlocked},
                                       {"card_place", cardPlace},
                                       {"adopt", adopt},
                                       {"status", status}})
            if (!HyprlandAPI::addLuaFunction(handle, "hyprflip", name, fn))
                throw std::runtime_error("Hyprflip: could not register Lua function");
        command = HyprlandAPI::registerHyprCtlCommand(
            handle, {.name = "hyprflip",
                     .match = IPC::Socket1::COMMAND_MATCH_PREFIX,
                     .handler = [](const IPC::Socket1::SRequest &req) -> IPC::Socket1::SResponse {
                         if (!controller)
                             return std::string("error: Hyprflip is not loaded.");
                         if (req.command.size() > MAX_IPC_COMMAND)
                             return std::string("error: Hyprflip command is too long.");
                         try {
                             const auto space = req.command.find(' ');
                             const auto action = space == std::string::npos ? "status" : req.command.substr(space + 1);
                             if (action == "status")
                                 return controller->status();
                             auto r = controller->action(action);
                             // Calls by id, quiet restores and announcements come from another program,
                             // which reads the reply; they never notify the desktop, even
                             // when malformed (a bare "restore quiet").
                             const bool quiet = action == "restore quiet" || action.starts_with("restore quiet ") ||
                                                action.starts_with("announce") || action == "dropzone" ||
                                                action.starts_with("dropzone ") || action == "stage" ||
                                                action.starts_with("stage ");
                             if (!action.starts_with("card ") && !quiet)
                                 controller->notify(r);
                             return (r.ok ? "ok: " : "error: ") + r.message;
                         } catch (const std::exception &err) {
                             return std::string("error: ") + err.what();
                         } catch (...) {
                             return std::string("error: Hyprflip internal error.");
                         }
                     }});
        if (!command)
            throw std::runtime_error("Hyprflip: could not register IPC command");
    } catch (...) {
        if (command)
            HyprlandAPI::unregisterHyprCtlCommand(handle, command);
        command.reset();
        controller.reset();
        handle = nullptr;
        throw;
    }
    return {"hyprflip", "Two real windows, two sides, one rotating card", "Hyprflip contributors", HYPRFLIP_VERSION};
}
APICALL EXPORT void PLUGIN_EXIT() {
    if (command && handle)
        HyprlandAPI::unregisterHyprCtlCommand(handle, command);
    command.reset();
    controller.reset();
    handle = nullptr;
}
