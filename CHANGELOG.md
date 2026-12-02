# Changelog / 更新记录

## FreeCamVR / interaction compatibility fix (2026-12-02, evening)

- FreeCamVR: `FreeCamVR_GetHands` wrote a larger struct (v2, with two extra button fields) than the released interaction mod (v1) reserves for it, overwriting 8 bytes of its stack every frame while interaction (F6) is on, with or without VR, which could break grabbing or crash with garbage pointers. `FreeCamVR_GetHands` now writes exactly the v1 layout; the v2 layout moved to the new export `FreeCamVR_GetHands2`.
- FreeCamVR：`FreeCamVR_GetHands` 写入的结构体（v2，多两个按键字段）比已发布的互动 mod（v1）预留的大，互动（F6）开启时每帧都会覆盖其栈上 8 字节（不论是否 VR），可能导致抓取失灵或野指针崩溃。现在 `FreeCamVR_GetHands` 只写 v1 大小，v2 改为新导出 `FreeCamVR_GetHands2`。

## FreeCamVR crash fix (2026-12-02)

- FreeCamVR: fixed a crash (access violation in FreeCamVR.dll) when another mod runs a background thread with a very shallow stack, e.g. the .NET finalizer thread of DivaInGameSearch's MmlCpkBridge.dll, opening the search screen crashed the game. A leftover diagnostic in FreeCamVR's QueryPerformanceCounter hook scanned 1 KB of stack without checking the thread's stack top; it is removed, and the remaining stack trace is bounded by the stack top.
- FreeCamVR: source now also in this repository (`FreeCamVR/src`).
- FreeCamVR：修复与其他 mod 的后台线程冲突导致的闪退（例如 DivaInGameSearch 打开搜索界面即闪退）。原因是 QueryPerformanceCounter 钩子里遗留的诊断代码扫描栈时没有检查栈顶；已删除，其余扫栈按栈顶截断。

## PV edition (2026-11-30)

- Interaction in PV playback on the character locked by FreeCamVR, including while the scene is frozen (FreeCamVR P / right B).
- VR hands via FreeCamVR (`FreeCamVR_GetHands`): grip grabs, trigger pokes; the grabbing hand sticks to the grabbed bone.
- Grab anywhere: two-bone IK for arms and legs (hinged knees / elbows, hip limits), whole-limb aim, chest / back lean, hip drag with planted feet; hair and cloth chains.
- Pokes anywhere on the body: per-part softness, membrane-over-fat dent profile, finger-shaped groove for oblique pokes, skin shear and pile-up, runtime subdivision of coarse meshes, finger collision.
- Joint positions from the motion skeleton when a costume skin lacks them; costume extra bones follow their parent links from the skin ex data.
- All poke parameters in `config.toml` `[poke]`, reloaded while playing.
- Toggle key F8 -> F6.

## PV 版（2026-11-30）

- 可在 PV 播放中与 FreeCamVR 锁定的角色互动，场景时停时也可以（FreeCamVR 的 P / 右手 B）。
- 通过 FreeCamVR 支持 VR 手：握持键抓握，扳机戳；抓握的手固定在被抓的骨骼上。
- 全身可抓：手臂和腿用双骨骼 IK（膝 / 肘铰链，髋关节限位），整条肢体指向，胸 / 背倾斜，拖动髋部时脚保持着地；头发和衣物链。
- 全身可戳：分部位软硬，膜下脂肪凹陷形状，斜戳的手指形凹槽，皮肤剪切和堆起，粗糙网格运行时细分，手指碰撞。
- 服装蒙皮缺少关节时从动作骨骼取关节位置；服装额外骨骼按蒙皮扩展数据的父子关系跟随。
- 戳的参数全部放在 `config.toml` 的 `[poke]`，游戏中修改即时重新读取。
- 开关键 F8 -> F6。

## v0.13.8

- The GitHub edition includes the native dressing-room plugin, bilingual guides, and English-named setting examples.
- The supported game version is Windows x64 Steam build 11004484.

- GitHub 发行版包含换装互动插件、中英文说明和英文命名的设置示例。
- 支持 Windows x64 Steam build 11004484。
