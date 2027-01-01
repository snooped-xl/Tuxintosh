-- Only loaded by the Tuxintosh login option. Leave other sessions alone.
hl.monitor({output="", mode="preferred", position="auto", scale=1})
hl.config({
    general={gaps_in=0, gaps_out=0, border_size=0},
    decoration={rounding=0, shadow={enabled=false}, blur={enabled=false}},
    animations={enabled=false},
    xwayland={enabled=true, force_zero_scaling=true},
    input={follow_mouse=0, accel_profile="flat"},
    misc={disable_autoreload=true, disable_hyprland_logo=true, disable_splash_rendering=true,
          background_color="rgb(0e1219)", enable_anr_dialog=false,
          exit_window_retains_fullscreen=true, vrr=1},
    render={direct_scanout=1},
    ecosystem={no_update_news=true, no_donation_nag=true},
    cursor={sync_gsettings_theme=false}
})
-- Float and center any non-Tuxintosh outer-compositor window (emergency terminal,
-- fallback dialogs, etc.) so it can never tile and split Tuxintosh in half.
hl.window_rule({
    name="tux-float-outer",
    match={initial_title="negative:^(Tuxintosh|Apfelkern)( — Display [0-9]+)?$"},
    float=true,
    center=true,
})
local control = '/usr/bin/python3 -IB "$TUX_CONTROLLER" '
local keys = {dont_inhibit=true, allow_input_capture=true, submap_universal=true}
local hw = {dont_inhibit=true, allow_input_capture=true, submap_universal=true, locked=true}
local hw_rep = {dont_inhibit=true, allow_input_capture=true, submap_universal=true, locked=true, repeating=true}
hl.bind("CTRL + ALT + Escape", hl.dsp.exec_cmd(control .. "emergency"), keys)
hl.bind("CTRL + ALT + Delete", hl.dsp.exec_cmd(control .. "session"), keys)
hl.bind("CTRL + ALT + Home", hl.dsp.exec_cmd(control .. "outputs"), keys)
hl.bind("CTRL + ALT + T", hl.dsp.exec_cmd("sh -c 'if [ -n \"$TERMINAL\" ]; then exec $TERMINAL; elif command -v xdg-terminal-exec >/dev/null; then exec xdg-terminal-exec; elif command -v kitty >/dev/null; then exec kitty; else exec konsole; fi'"), keys)
hl.bind("CTRL + ALT + A", hl.dsp.exec_cmd("sh -c 'if [ -n \"$TUX_EDITOR\" ]; then exec sh -c \"$TUX_EDITOR\"; elif [ -n \"$VISUAL\" ]; then exec sh -c \"$VISUAL\"; elif [ -n \"$EDITOR\" ]; then exec sh -c \"$EDITOR\"; elif command -v antigravity >/dev/null; then exec antigravity; elif command -v code >/dev/null; then exec code; elif command -v codium >/dev/null; then exec codium; elif command -v zed >/dev/null; then exec zed; elif command -v xdg-open >/dev/null; then exec xdg-open .; fi'"), keys)
hl.bind("XF86AudioMicMute", hl.dsp.exec_cmd(control .. "mic-mute"), hw)
hl.bind("XF86AudioMute", hl.dsp.exec_cmd(control .. "volume-mute"), hw)
hl.bind("XF86AudioRaiseVolume", hl.dsp.exec_cmd(control .. "volume-up"), hw_rep)
hl.bind("XF86AudioLowerVolume", hl.dsp.exec_cmd(control .. "volume-down"), hw_rep)
hl.bind("XF86MonBrightnessUp", hl.dsp.exec_cmd(control .. "brightness-up"), hw_rep)
hl.bind("XF86MonBrightnessDown", hl.dsp.exec_cmd(control .. "brightness-down"), hw_rep)
-- Touchpad toggle: standard XKB, evdev code:538, and Windows Precision Touchpad Ctrl+Super+F24
hl.bind("XF86TouchpadToggle", hl.dsp.exec_cmd(control .. "touchpad-toggle"), hw)
hl.bind("CTRL + SUPER + XF86TouchpadToggle", hl.dsp.exec_cmd(control .. "touchpad-toggle"), hw)
hl.bind("CTRL + SUPER + F24", hl.dsp.exec_cmd(control .. "touchpad-toggle"), hw)
hl.bind("code:538", hl.dsp.exec_cmd(control .. "touchpad-toggle"), hw)
hl.bind("XF86TouchpadOff", hl.dsp.exec_cmd(control .. "touchpad-off"), hw)
hl.bind("XF86TouchpadOn", hl.dsp.exec_cmd(control .. "touchpad-on"), hw)
-- Keyboard backlight, ASUS Aura (Fn+F4), Fan Profile (Fn+F5), Armoury Crate, Display switch
hl.bind("XF86KbdBrightnessUp", hl.dsp.exec_cmd(control .. "kbd-up"), hw_rep)
hl.bind("XF86KbdBrightnessDown", hl.dsp.exec_cmd(control .. "kbd-down"), hw_rep)
hl.bind("XF86Launch4", hl.dsp.exec_cmd(control .. "asus-aura"), hw)
hl.bind("XF86Fn_F5", hl.dsp.exec_cmd(control .. "asus-profile"), hw)
hl.bind("XF86Launch3", hl.dsp.exec_cmd(control .. "asus-rog"), keys)
hl.bind("XF86DisplayToggle", hl.dsp.exec_cmd(control .. "outputs"), keys)
hl.bind("XF86Display", hl.dsp.exec_cmd(control .. "outputs"), keys)
hl.on("hyprland.start", function()
    hl.exec_cmd(control .. "ready")
    hl.exec_cmd("sh -c 'command -v hyprsunset >/dev/null && ! pgrep -x hyprsunset >/dev/null && exec hyprsunset --identity'")
end)
