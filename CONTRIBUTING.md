# Contributing to PyroWave for LunaLux

Issues and pull requests are welcome.
For a bug, include the machine, the GPU, and the output of `lunalux-probe codecs`.

## Before a pull request

```sh
scripts/build.sh          # build and tests
scripts/acceptance.sh     # quality and speed, unattended
scripts/license-check.sh
```

Both backends share the code in `src/` above `src/backend.h`.
A change there can break the other platform: build on a Mac **and** on Linux.
`scripts/linux-build.sh <host>` does the Linux half from a Mac.
There is no hosted CI. Say in the pull request which builds you ran.

## Rules

- **One branch per change**, one subject per pull request.
- **Stage by path.** `git add <file> …`, never `git add -A`.
- **Commits carry the author's name only.** No generated-by lines and no co-author trailers for tools, of any kind.
- **MIT** for everything here. A new dependency must be permissive and listed in [NOTICE](NOTICE).
- **The ABI is the engine's.** The header in `include/` is a copy. A change to the contract starts in [lunalux-engine](https://github.com/lunalux-2110/lunalux-engine).
- **Read [vendor/VENDORING.md](vendor/VENDORING.md) before touching `vendor/`.** Both trees are patched, and one patched shader has a committed compiled form.
