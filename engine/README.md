# Koï's engine

Runs a Switch game's own ARM64 code directly and draws with Metal on a Mac; on Windows, runs it translated for the PC's processor and draws with Vulkan. It is a program of its own, `koi_engine`, that Koï starts; `nx.py install` prepares a game for it. What works and what does not: [ENGINE.md](../ENGINE.md).

It comes from [stonejing/nxnative](https://github.com/stonejing/nxnative), cut down to what Koï uses and changed since; [where its parts come from](docs/PROVENANCE.md).

## Building

```sh
micromamba create -y -p engine/build/env -f engine/environment.yml
app/build.sh   # calls engine/build.sh
```

On Windows, `build.ps1` does the same; `app/release_windows.ps1` calls it.

## Licences

| Part | Licence |
| --- | --- |
| The engine's own code, from nxnative | [MIT](LICENSE) |
| `third_party/eden`: the shader translator, from Eden and yuzu, changed where marked `nxnative:` | [GPL-3.0-or-later](third_party/eden/LICENSE.txt) (yuzu's part: GPL-2.0-or-later) |
| `third_party/sirit`: changed where marked `nxnative:` | [BSD-3-Clause](third_party/sirit/LICENSE.txt) |
| `third_party/smaa` | [MIT](third_party/smaa/LICENSE.txt) |

The programs built from it, `koi_engine` and `nxxlate`, contain Eden's translator: they are distributed under the **GPL-3.0-or-later**, and this folder is their source. Koï itself, the rest of the repository, is a separate program under the MIT licence. The libraries that go with the engine are listed in `LIBRARIES.txt`, inside the app.
