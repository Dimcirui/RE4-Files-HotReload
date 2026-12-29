# RE4 Files Hot Reload

[English](README.md) | 简体中文

生化危机4重制版的资源热重载插件（REFramework 原生插件）。游戏运行时，在 `natives` 下保存松散 mod 文件后立即生效。

移植自怪物猎人荒野的 [MHWS-Files-HotReload](https://github.com/AleksKavil/MHWS-Files-HotReload)。

## 支持的文件

| 类型 | 保存后的效果 |
|---|---|
| mesh、mdf2、tex、mmtr | 场景中使用它们的网格与材质换用新文件 |
| chain、jcns、gpuc | 使用它的物理链、关节约束、布料换用新文件。换入骨骼不同的网格或结构不同的 gpuc 时重建布料；两者不匹配时布料暂时关闭 |
| motlist、motbank | 使用它的角色与武器换用新文件，动作在下一次开始播放时生效 |
| rtex、sfur | 使用它的组件换用新文件。毛的参数在 pfb 中另存有一份，也要一并修改，否则重新载入角色后会恢复旧值 |
| efx、uvs | 使用它的特效换用新文件，正在播放的重新播放。改动 uvs 时，只有 efx 也放在 `natives` 中的特效会随之更新 |
| pfb | 改动的数值写入场景中已有的对象，增删的组件也在场景中出现或消失；文件没改的数值保持游戏当前的值。之后生成的对象使用新文件 |
| user | 文件中改动的字段写入游戏正在使用的数据 |
| skeleton | 骨骼结构相同时，新的旋转、位置、缩放当场生效；结构不同时，共有骨骼按新文件放置，新增骨骼读档后出现 |

其他类型须重启游戏或读档。

## 安装

1. 安装 RE4 版 [REFramework](https://github.com/praydog/REFramework)。
2. 把 `re4_hot_reload.dll` 放进 `RESIDENT EVIL 4  BIOHAZARD RE4\reframework\plugins\`。
3. 启动游戏。

## 日志与反馈

- 记录写入游戏目录的 `re2_framework_log.txt`，前缀为 `[re4_hot_reload]`。
- 启动时核对所依赖的引擎结构（以 `Layout check:` 开头的行），不通过的功能自动停用。游戏更新后出现问题时先看这里。
- 异常记录写入 `reframework\data\re4_hot_reload_crash.log`。
- 读档卡住时，在日志中查找 `has not finished loading for over 10 s`：列出的贴图通常在 `natives` 中缺失。

反馈崩溃时请附上以上两个日志与 `reframework_crash.dmp`（如有），并说明当时保存了哪个文件。

## 编译

需要 Visual Studio 2022 或 Build Tools，含 C++ 桌面开发（包括 CMake 与 Ninja）。

```bat
build.bat
```

输出 `build\re4_hot_reload.dll`。`build.bat -DFILE_HOTRELOAD_VERBOSE=ON` 编译出带详细日志的版本。

## 许可

[MIT](LICENSE)。`include/reframework` 中的 REFramework 插件头文件使用[其自身的 MIT 许可](include/reframework/LICENSE)。
