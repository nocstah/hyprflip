-- Owned binding registry. Plain preferences are parsed, never evaluated.
local M = { version = 1 }
local names = {
    -- "turn window over" is the face key's earlier name, in configs from before.
    ["change face"]="flip", ["turn window over"]="flip",
    ["unfold, fold or create a card"]="create",
    ["unfold or fold both faces"]="create", ["edit card"]="edit",
    ["open saved card"]="library", ["hold to peek at the other side"]="peek",
    ["find an app in cards"]="find",
    ["separate windows"]="unpair", ["mark first side"]="mark",
    ["attach second side"]="pair", ["attach pane beside"]="attach_h",
    ["attach pane below"]="attach_v", ["release focused pane"]="release",
    ["attach app as a new face"]="attach_face",
    ["go to face 1"]="face_1", ["go to face 2"]="face_2",
    ["go to face 3"]="face_3", ["go to face 4"]="face_4",
    ["fullscreen the whole card"]="fullscreen", ["cancel pairing"]="cancel",
}
local entries, preferences = {}, {}
local function chord(mask, key)
    if type(mask) ~= "number" or mask % 1 ~= 0 or mask < 1 or mask > 77
       or type(key) ~= "string" or not key:match("^[%w_]+$") or #key > 40 then return nil end
    local parts = {}
    local bits = {{64,"SUPER"},{4,"CTRL"},{8,"ALT"},{1,"SHIFT"}}
    local remaining = mask
    for _, bit in ipairs(bits) do
        if math.floor(mask / bit[1]) % 2 == 1 then
            parts[#parts+1] = bit[2]
            remaining = remaining - bit[1]
        end
    end
    if remaining ~= 0 or mask == 1 then return nil end
    parts[#parts+1] = key
    return table.concat(parts, " + ")
end
local xdg_state = os.getenv("XDG_STATE_HOME")
local home = os.getenv("HOME")
local root = (xdg_state and xdg_state ~= "") and xdg_state or ((home and home ~= "") and (home .. "/.local/state") or nil)
local file = root and io.open(root .. "/hyprflip/shortcuts", "r") or nil
if file then
    for line in file:lines() do
        local id, mask, key = line:match("^([%w_]+)\t(%d+)\t([%w_]+)$")
        if id and chord(tonumber(mask), key) then preferences[id] = chord(tonumber(mask), key) end
    end
    file:close()
end
-- A key another module claims in the global table hyprflip_claimed_keys (chord -> owner) is that module's to bind.
-- Hyprland makes a new Lua state at each reload, so a claim lasts as long as the module that makes it is loaded.
local aliases = {SUPER="SUPER", WIN="SUPER", LOGO="SUPER", MOD4="SUPER", CTRL="CTRL", CONTROL="CTRL",
                 ALT="ALT", MOD1="ALT", SHIFT="SHIFT"}
local function canonical(value)
    local mods, key = {}, nil
    for part in tostring(value):gmatch("[^+]+") do
        local word = part:match("^%s*(.-)%s*$"):upper()
        if key then
            if not aliases[key] then return nil end
            mods[aliases[key]] = true
        end
        key = word
    end
    if not key or key == "" then return nil end
    local text = {}
    for _, name in ipairs({"SUPER", "CTRL", "ALT", "SHIFT"}) do if mods[name] then text[#text+1] = name end end
    text[#text+1] = key
    return table.concat(text, "+")
end
local function claimed(value)
    local claims = rawget(_G, "hyprflip_claimed_keys")
    if type(claims) ~= "table" then return false end
    local wanted = canonical(value)
    if not wanted then return false end
    for chord in pairs(claims) do
        if type(chord) == "string" and canonical(chord) == wanted then return true end
    end
    return false
end
function M.bind(default, callback, options)
    options = options or {}
    local id = names[(options.description or ""):gsub("^Hyprflip: ", "")]
    if not id then return hl.bind(default, callback, options) end
    if entries[id] and entries[id].handle then entries[id].handle:remove() end
    local value = preferences[id] or default
    if claimed(value) then
        entries[id] = nil
        return nil
    end
    local handle = hl.bind(value, callback, options)
    entries[id] = {handle=handle, callback=callback, options=options, chord=value}
    return handle
end
function M.unbind(default)
    if type(default) ~= "string" then return end
    -- The setup module replaces the basic O action. Remove only our own handle.
    for id, entry in pairs(entries) do
        if entry.chord:upper() == default:upper() then
            if entry.handle then entry.handle:remove() end
            entries[id] = nil
        end
    end
end
function M.configure(id, mask, key)
    local entry, value = entries[id], chord(mask, key)
    if not entry or not value or claimed(value) then return false end
    local previous_chord = entry.chord
    if entry.handle then entry.handle:remove() end
    local handle = hl.bind(value, entry.callback, entry.options)
    if not handle then
        entry.handle = hl.bind(previous_chord, entry.callback, entry.options)
        entry.chord = previous_chord
        return false
    end
    entry.handle = handle
    entry.chord = value
    return true
end
return M
