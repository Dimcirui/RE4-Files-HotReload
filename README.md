# RE4 Files Hot Reload

English | [简体中文](README.zh-CN.md)

Resource hot reload for Resident Evil 4 (2023), as a native REFramework plugin. Save a loose mod file under `natives` and the change takes effect in the running game.

Ported from [MHWS-Files-HotReload](https://github.com/AleksKavil/MHWS-Files-HotReload), the Monster Hunter Wilds plugin.

## Supported files

| Type | Effect after saving |
|---|---|
| mesh, mdf2, tex, mmtr | Meshes and materials using them in the scene switch to the new file |
| chain, jcns, gpuc | Physics chains, joint constraints and cloth using it switch to the new file. Cloth is rebuilt when a mesh with other bones or a gpuc of another structure comes in, and switched off while the two do not match |
| motlist, motbank | Characters and weapons using it switch to the new file; motions use it from the next time they start |
| rtex, sfur | Components using it switch to the new file. Fur parameters are also stored in the pfb: change them there too, or the old values return when the character is loaded again |
| efx, uvs | Effects using it switch to the new file, and the ones playing restart. A changed uvs reaches the effects whose efx is also under `natives` |
| pfb | Changed values are written into the objects already in the scene, and added or removed components appear or disappear there. Values the file did not change keep what the game set. Objects created later use the new file |
| user | Fields changed in the file are written into the data the game is using |
| skeleton | Same bone structure: new rotations, positions and scales apply immediately. Different structure: shared bones follow the new file, added bones appear after loading a save |

Other types need a game restart or loading a save.

## Installation

1. Install [REFramework](https://github.com/praydog/REFramework) for RE4.
2. Put `re4_hot_reload.dll` into `RESIDENT EVIL 4  BIOHAZARD RE4\reframework\plugins\`.
3. Start the game.

## Logs and bug reports

- Messages are written to `re2_framework_log.txt` in the game folder, prefix `[re4_hot_reload]`.
- At startup the plugin checks the engine structures it relies on (lines starting with `Layout check:`) and turns off the features whose check fails. Look here first after a game update.
- Exceptions are recorded in `reframework\data\re4_hot_reload_crash.log`.
- If loading a save hangs, look for `has not finished loading for over 10 s` in the log: a listed texture is usually missing from `natives`.

For a crash report, attach both logs and `reframework_crash.dmp` if present, and say which file you saved.

## Building

Requires Visual Studio 2022 or Build Tools with the C++ desktop workload (CMake and Ninja included).

```bat
build.bat
```

The output is `build\re4_hot_reload.dll`. `build.bat -DFILE_HOTRELOAD_VERBOSE=ON` builds a version with detailed logs.

## License

[MIT](LICENSE). The REFramework plugin headers in `include/reframework` are under [their own MIT license](include/reframework/LICENSE).
