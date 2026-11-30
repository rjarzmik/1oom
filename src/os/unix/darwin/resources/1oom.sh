#!/bin/sh
### 1oom.sh - Launcher for Master of Orion

script=$(readlink -f "$0")
script_dir=$(dirname "$script")
resources_dir="$script_dir/../Resources"

soundfont=$(ls -1 "$resources_dir"/*.sf2 | head -1)
if [ -r "$soundfont" ]; then
  set -- "$@" -sdlmixersf "$soundfont"
fi

exec $script_dir/1oom_classic_* -data "$resources_dir/data" "$@"
