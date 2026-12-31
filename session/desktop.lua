-- Only loaded by the Tuxintosh login option. Leave other sessions alone.
hl.monitor({output="", mode="preferred", position="auto", scale=1})
hl.config({
    general={gaps_in=0, gaps_out=0, border_size=0},
    decoration={rounding=0, shadow={enabled=false}, blur={enabled=false}},
    animations={enabled=false},
    xwayland={enabled=true, force_zero_scaling=true},
    input={follow_mouse=0, accel_profile="flat"},
    misc={disable_autoreload=true, disable_hyprland_logo=true, disable_splash_rendering=true,
          background_color="rgb(0e1219)", enable_anr_dialog=false},
    render={direct_scanout=1},
    ecosystem={no_update_news=true, no_donation_nag=true},
    cursor={sync_gsettings_theme=false}
})
local control = '/usr/bin/python3 -IB "$TUX_CONTROLLER" '
local keys = {dont_inhibit=true, allow_input_capture=true, submap_universal=true}
local hw = {dont_inhibit=true, allow_input_capture=true, submap_universal=true, locked=true}
local hw_rep = {dont_inhibit=true, allow_input_capture=true, submap_universal=true, locked=true, repeating=true}
hl.bind("CTRL + ALT + Escape", hl.dsp.exec_cmd(control .. "emergency"), keys)
hl.bind("CTRL + ALT + Delete", hl.dsp.exec_cmd(control .. "session"), keys)
hl.bind("CTRL + ALT + Home", hl.dsp.exec_cmd(control .. "outputs"), keys)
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
hl.on("hyprland.start", function()
    hl.exec_cmd(control .. "ready")
end)
