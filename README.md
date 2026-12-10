# allam

simple llama daemon. Runs `llama-server` in router mode and lets a CLI or UI widget control it over a unix socket.

## features

- adjust batch size (`-ub` / `-b`), applied as soon as the server is idle
- load and unload model weights, JSON replies, one line per command
- memory view: KV, compute and MTP buffer sizes, KV in use, RAM and swap
- prompt cache on disk: slot state is saved when idle and before unload, restart or stop, and restored (then deleted) on the next load

Tech stack: C++20, cpp-httplib, nlohmann/json, CMake, Nix.

## usage

```sh
nix build                     # or: direnv allow && cmake -B build && cmake --build build
cp allam.conf.example ~/.config/allam/allam.conf
allam start                   # background, log: ~/.local/state/allam/allam.log
allam status                  # {"ok":true,"phase":"running","ubatch":512,...}
allam ls                      # numbered list, also: list, models
allam load <model>            # full name, unique part of it, or index
allam unload [model]
allam mem                     # buffer sizes need -lv 4 in the server args
allam batch <ubatch> [batch]  # refused if it likely won't fit, append force to override
allam stop | restart          # restart re-reads the config
```

Socket: `$XDG_RUNTIME_DIR/allam.sock` (override with `ALLAM_SOCKET`).

## prompt cache on disk

- `slot_cache`: directory for the saved slots, passed as `--slot-save-path`. Unset turns the feature off.
- `slot_save_idle` (default 60): save this many seconds after the last request.
- `idle_unload` (default 0, off): save, then unload the model after this many idle seconds.

Files are `<model>.<slot>.bin`, deleted once restored. A restore only goes into an empty, idle slot: when a
request triggers the load itself, it usually reaches the slot first and the file is dropped. Loads that allam
starts (`allam load`, `batch`, `restart`) restore before any request. Use `idle_unload` instead of the
server's `--sleep-idle-seconds`: allam cannot save before the server sleeps.

License: MIT
