-- Hyprflip module search path (works with or without Omarchy).
do
    local xdg = os.getenv("XDG_CONFIG_HOME")
    local home = os.getenv("HOME")
    local root = (xdg and xdg ~= "") and xdg or ((home and home ~= "") and (home .. "/.config") or nil)
    if root then
        local pattern = root .. "/?.lua;"
        if not package.path:find(pattern, 1, true) then
            package.path = pattern .. package.path
        end
    end
end
