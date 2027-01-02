-- Share owned shortcut handles with OmaCards when guided setup is installed.
local ok_shortcuts, shortcuts = pcall(require, "hypr.hyprflip-shortcuts")
if not ok_shortcuts then shortcuts = hl end

-- Optional guided creation and editing, after the other Hyprflip bindings.
-- Installed by scripts/install-setup.py.
require("hypr.hyprflip-preferences")

local function shell_quote(value)
    return "'" .. value:gsub("'", "'\\''") .. "'"
end

shortcuts.unbind("SUPER + CTRL + ALT + O")
shortcuts.bind("SUPER + CTRL + ALT + O", function()
    local m = _G.inapse_spaces
    if type(m) == "table" and type(m.fold) == "function" then
        local ok, handled = pcall(m.fold)
        if ok and handled then return end
    end
    local plugin = hl.plugin.hyprflip
    if not plugin or not plugin.unfold then return end
    if plugin.in_container and plugin.in_container() then
        plugin.unfold()
        return
    end
    local window = hl.get_active_window()
    if not window then
        hl.dispatch(hl.dsp.exec_cmd("notify-send --app-name=Hyprflip Hyprflip " ..
            shell_quote("Focus the window you want on the front, then use Create card again.")))
        return
    end
    local home = os.getenv("HOME")
    if not home or home == "" then return end
    local helper = home .. "/.local/lib/hyprflip/setup.py"
    hl.dispatch(hl.dsp.exec_cmd("python3 " .. shell_quote(helper) .. " --front " .. shell_quote(tostring(window.address))))
end, { description = "Hyprflip: unfold, fold or create a card" })

shortcuts.unbind("SUPER + CTRL + ALT + C")
shortcuts.bind("SUPER + CTRL + ALT + C", function()
    local home = os.getenv("HOME")
    if not home or home == "" then return end
    local helper = home .. "/.local/lib/hyprflip/setup.py"
    hl.dispatch(hl.dsp.exec_cmd("python3 " .. shell_quote(helper) .. " --cards"))
end, { description = "Hyprflip: edit card" })

shortcuts.unbind("SUPER + CTRL + ALT + L")
shortcuts.bind("SUPER + CTRL + ALT + L", function()
    local home = os.getenv("HOME")
    if not home or home == "" then return end
    local helper = home .. "/.local/lib/hyprflip/setup.py"
    hl.dispatch(hl.dsp.exec_cmd("python3 " .. shell_quote(helper) .. " --launch"))
end, { description = "Hyprflip: open saved card" })

shortcuts.unbind("SUPER + CTRL + ALT + K")
shortcuts.bind("SUPER + CTRL + ALT + K", function()
    local home = os.getenv("HOME")
    if not home or home == "" then return end
    local helper = home .. "/.local/lib/hyprflip/setup.py"
    hl.dispatch(hl.dsp.exec_cmd("python3 " .. shell_quote(helper) .. " --find"))
end, { description = "Hyprflip: find an app in cards" })

if hl.plugin.hyprflip then
    -- Forward flips from an uncarded floating window to an active companion's host card
    -- (e.g. Inapse Spaces Main Herdr) without stealing focus; otherwise flip normally.
    if not ok_shortcuts then hl.unbind("SUPER + CTRL + ALT + Tab") end
    shortcuts.bind("SUPER + CTRL + ALT + Tab", function()
        local plugin = hl.plugin.hyprflip
        if not plugin then return end
        local m = _G.inapse_spaces
        if type(m) == "table" and type(m.should_forward_flip) == "function" and type(m.flip) == "function" then
            local ok, forwarded = pcall(m.should_forward_flip)
            if ok and forwarded then
                local ok_flip, handled = pcall(m.flip)
                if ok_flip and handled then return end
            end
        end
        if plugin.flip then plugin.flip() end
    end, { description = "Hyprflip: change face" })
end

if hl.plugin.hyprflip and hl.plugin.hyprflip.peek then
    shortcuts.unbind("SUPER + CTRL + ALT + SPACE")
    shortcuts.bind("SUPER + CTRL + ALT + SPACE", function()
        local plugin = hl.plugin.hyprflip
        if plugin and plugin.peek then plugin.peek() end
    end, { description = "Hyprflip: hold to peek at the other side" })
    -- Hyprflip observes the triggering key’s physical release, including when the
    -- modifiers are released first. Clicking or typing keeps the visible side.
end

if hl.plugin.hyprflip and hl.plugin.hyprflip.face_size then
    -- Omarchy's Super+J toggles the focused split, but on a native card the
    -- layout only sees the whole card's tile. On a face with several apps,
    -- flip that face between beside and stacked instead. A window in no card,
    -- even beside one, keeps its own split.
    local function face_apps(plugin)
        -- the apps on the shown face of the card the focused window is in
        if plugin.card_of then
            local ok, id, apps = pcall(plugin.card_of)
            if ok then return id and apps or 0 end
        end
        -- Older cores: with nearby_card on, face_size() also answers for the
        -- card beside a window in no card; card_box() only for a card's windows.
        local apps = plugin.face_size()
        if apps < 2 or not plugin.card_box then return apps end -- a core from before nearby_card
        local window = hl.get_active_window()
        local ok, x = pcall(plugin.card_box, window and window.address)
        return (not ok or x ~= nil) and apps or 0
    end
    hl.unbind("SUPER + J")
    hl.bind("SUPER + J", function()
        local plugin = hl.plugin.hyprflip
        if plugin and plugin.face_size and face_apps(plugin) >= 2 then
            plugin.layout("toggle")
        else
            hl.dispatch(hl.dsp.layout("togglesplit"))
        end
    end, { description = "Toggle window split" })
end

if hl.plugin.hyprflip and hl.plugin.hyprflip.fullscreen then
    -- Whole-card fullscreen for dwindle and floating cards; apps keep their
    -- own fullscreen state, so browsers keep their toolbars.
    shortcuts.unbind("SUPER + CTRL + ALT + Return")
    shortcuts.bind("SUPER + CTRL + ALT + Return", function()
        local plugin = hl.plugin.hyprflip
        if plugin and plugin.fullscreen then plugin.fullscreen() end
    end, { description = "Hyprflip: fullscreen the whole card" })
end

if hl.plugin.hyprflip and hl.plugin.hyprflip.attach then
    -- Grow or shrink a card: add the focused app beside or below the card it
    -- moves into, or take the focused app out of its card.
    local function run(action, argument)
        return function()
            local plugin = hl.plugin.hyprflip
            if plugin and plugin[action] then plugin[action](argument) end
        end
    end
    shortcuts.bind("SUPER + CTRL + ALT + H", run("attach", "horizontal"), { description = "Hyprflip: attach pane beside" })
    shortcuts.bind("SUPER + CTRL + ALT + V", run("attach", "vertical"), { description = "Hyprflip: attach pane below" })
    shortcuts.bind("SUPER + CTRL + ALT + E", run("release"), { description = "Hyprflip: release focused pane" })
    shortcuts.bind("SUPER + CTRL + ALT + N", run("attach", "face"), { description = "Hyprflip: attach app as a new face" })
    if hl.plugin.hyprflip.face then
        -- Straight to a face of the focused card, sliding past the ones between.
        for n = 1, 4 do
            shortcuts.bind("SUPER + CTRL + ALT + " .. n, run("face", n), { description = "Hyprflip: go to face " .. n })
        end
    end
    if hl.plugin.hyprflip.pick then
        hl.unbind("SUPER + CTRL + ALT + SHIFT + O")
        hl.bind("SUPER + CTRL + ALT + SHIFT + O", function()
            local plugin = hl.plugin.hyprflip
            if plugin and plugin.pick then plugin.pick() end
        end, { description = "Hyprflip: build card on screen" })
    end
end
