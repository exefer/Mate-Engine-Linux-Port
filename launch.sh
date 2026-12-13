#!/bin/bash

here="$(dirname "$(realpath "${BASH_SOURCE[0]}")")"

# Opt-in native Wayland mode: "mateengine --layer-shell" or MATE_LAYER_SHELL=1.
if [[ "$1" == "--layer-shell" ]]; then
  MATE_LAYER_SHELL=1
  shift
fi
if [[ $MATE_LAYER_SHELL == 1 ]]; then
  if [[ -z $WAYLAND_DISPLAY || $XDG_CURRENT_DESKTOP == *GNOME* ]]; then
    echo "Layer-shell mode needs a Wayland compositor with wlr-layer-shell (not GNOME). Using X11."
  elif [[ ! -f "$here/libmatelayer.so" || ! -f "$here/libmateswapchain.so" ]]; then
    echo "libmatelayer.so / libmateswapchain.so are missing. Using X11."
  else
    export MATE_LAYER_SHELL=1 GDK_BACKEND=wayland
    LD_PRELOAD="$here/libmatelayer.so${LD_PRELOAD:+:$LD_PRELOAD}" \
      exec "$here/MateEngineX.$(uname -m)" -force-wayland "$@"
  fi
fi
unset MATE_LAYER_SHELL

export GDK_BACKEND=x11

if [[ $XDG_SESSION_DESKTOP == "Hyprland"* ]]; then
  echo "Hyprland detected"
  # hyprland seems to need these variables as well to create a transparent xwayland window
  export XDG_BACKEND=x11
  export SDL_VIDEODRIVER=x11 
else
  echo "Unknown windowmanager"
fi

visual_id=$(glxinfo 2>/dev/null | grep -i "32 tc  0  32  0 r  y .   8  8  8  8 .  .   0 24  8" | head -n1 | awk '{print $1}')

if [ -z "$visual_id" ]; then
    visual_id=$(glxinfo 2>/dev/null | grep -i "32 tc  0  32  0 r  y" | head -n1 | awk '{print $1}')
fi

if [ -z "$visual_id" ]; then
    visual_id=$(xdpyinfo 2>/dev/null | grep -A 2 "visual id" | grep -B 5 "depth:.* .*32 planes" | grep "visual id" | awk '{print $3}' | head -n1)
fi

echo "Visual ARGB: $visual_id"

echo "\`\`\`"

export SDL_VIDEO_X11_VISUALID=$visual_id

SDL_VIDEO_X11_VISUALID=$visual_id "$(dirname "$(realpath "${BASH_SOURCE[0]}")")/MateEngineX.$(uname -m)" "$@" | grep -v "[Vulkan init] extensions: "

echo "\`\`\`"
