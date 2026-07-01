#!/usr/bin/env bash
# Re-apply the wallpaper whenever a monitor is (re)connected — e.g. the
# MS9133 USB display (DVI-I-1 via the ms9133d/evdi daemon), which appears
# after login and whenever the daemon restarts. swww 0.11 does not pick up
# hotplugged evdi outputs at all, so if the new output is unknown to the
# swww daemon we restart it, then re-apply the current wallpaper everywhere.

FALLBACK="$HOME/Pictures/Wallpapers/Ship_on_Stormy_Seas.jpg"
sock="$XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/.socket2.sock"

socat -U - UNIX-CONNECT:"$sock" | while read -r ev; do
	case "$ev" in
	monitoradded*)
		mon="${ev#monitoradded>>}"
		sleep 1
		img=$(swww query 2>/dev/null |
			sed -n 's/.*currently displaying: image: //p' | head -1)
		[ -n "$img" ] || img="$FALLBACK"
		if ! swww query 2>/dev/null | grep -q "^: ${mon}:"; then
			pkill -x swww-daemon
			sleep 0.5
			swww-daemon --quiet &
			sleep 1
		fi
		[ -f "$img" ] && swww img "$img"
		;;
	esac
done
