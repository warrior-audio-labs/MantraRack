# Mantra Rack plugin

Rack-side adapter for Mantra. It shares Rack module, parameter, port, and cable facts over a loopback WebSocket on ports 39131 to 39138, deliberately distinct from the Ableton Remote Script range, and executes control commands through Rack undo history. The front end endpoint for Rack is ws://localhost:39131.

## Build

    make

Uses the Rack SDK 2.6.6 for macOS arm64 at $(HOME)/Rack-SDK by default, or RACK_DIR from the environment if set. The SDK path must contain no spaces for Make's include lines. A reference copy of the identical SDK lives in ../research, but that path contains spaces and cannot be used as RACK_DIR. The machine’s Rack is 2.6.6, matching this SDK.

    make dist   # packaged plugin under dist/
    make install  # build, package, and install into the Rack user plugin folder
