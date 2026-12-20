# TrayWhite

Windows 11 任务栏托盘图标自动黑白适配小工具：深色任务栏背景用白色图标/文字，浅色任务栏背景用黑色图标/文字。

## 工作方式

- 后台常驻，无主窗口；右键托盘图标可切换 **自动跟随背景 / 白色 / 黑色 / 开机自启动 / 隐藏托盘图标 / 退出**。
- 选择「隐藏托盘图标」后不再在托盘显示 `TW` 图标，程序继续在后台运行；再次双击运行这个 EXE 即可让托盘图标重新显示。
- 「自动跟随背景」只采样任务栏右侧托盘区域的底色亮度（单次 `BitBlt` 拷贝到内存 DIB 后按 8×7 网格取中位数，避开应用图标/悬浮高亮的干扰，也避免逐点 `GetPixel` 在部分显卡驱动上每次耗时数毫秒拖慢消息循环），自动模式下每 16 ms（一帧）采样一次，带迟滞与连续 3 次确认（约 32 ms），只在状态真正稳定改变时通知 Explorer；手动「白色/黑色」模式不再采样以节省资源，切回「自动」时立刻按当前像素判定。
- 颜色切换要「快且优雅」：200 ms 快出缓落（EaseOutCubic）渐变，前 ~60 ms 就完成大半、余下柔和收尾；文字前景色、位图字形叠层、微信徽标双层交叉淡入淡出、以及本程序自己的 `TW` 托盘图标同步从白到黑 / 从黑到白按帧率（16 ms）平滑过渡，不再生硬跳变，也不拖泥带水。
- 两个文件，无运行库、无安装程序：
  - `TrayWhite.exe`
  - `TrayWhiteExplorerAdapter.dll`（必须与 EXE 放在同一文件夹）
- 默认开启开机自启动（`HKCU\...\Run\TrayWhite` 指向当前 EXE 路径）；可在右键菜单勾选/取消「开机自启动」，选择会记在 `HKCU\Software\TrayWhite\Startup`。
- 退出时恢复所有被修改的托盘文字/图标与 Explorer 内部状态；不常驻占用 DLL。

## 处理范围

随背景自动变色的托盘项目：

- 时间、日期（作为一组同步切换）
- 原生 Wi-Fi / 网络图标、原生音量图标
- 隐藏图标箭头 `^`
- 输入法状态「中 / 英 / A」图标（任务栏输入指示的字形，随背景变白 / 变黑；微软拼音的文本字形「中 / 拼 / 英」及其模式图标同样处理）
- 输入法禁用图标（打开快速设置/通知中心等无文本输入焦点时，输入指示位置出现的「× / 已禁用输入法」符号：深色背景变白，浅色背景变黑）
- 微信输入法任务栏圆形徽标（`SystemTray.LanguageImageIconContent`，仅任务栏这一枚，不涉及点击后弹出窗口里的图标）：深色背景时外圈变白、内部图标变黑；浅色背景时外圈变黑、内部图标变白
- EarTrumpet 托盘图标

不处理（始终保持原色）：

- 微信 App 的托盘图标（含 wechat / 微信可访问名的图标）
- 其他未列出的第三方托盘图标
- 电池、麦克风图标（本项目不涉及）

实现说明：时间、日期、网络/音量字形、`^` 以及输入指示里的文本字形（`SystemTray.IconView` 可访问名含「任务栏输入指示」的整棵子树，包括微软拼音的 `LanguageTextIconContent`、模式文本 `TextIconContent` 与禁用状态 `×` 图标）使用同一支共享画刷修改 XAML `TextBlock.Foreground`，切换颜色时按缓动逐帧插值灰度；文字输入指示若重建，会在 250 ms 内自动重新着色。「中/英/A」与 EarTrumpet 在当前 Windows 11 上是位图 `Image`，为其叠加一层同尺寸、保留原始透明轮廓的白色剪影，切换颜色时与原始图按缓动交叉淡化（深色→浅色时淡出剪影、浅色→深色时淡入剪影，返回深色时直接用保留的剪影位图立即开始淡入，同时异步复核字形），原始 `Image.Source` 与 Explorer 绑定保持不变。输入法字形（`SoftwareBitmapSource`）在切换中/英/A 时由 Explorer 原地更新像素，因此两种颜色模式下都每 250 ms 刷新已跟踪图标（字形每 tick，其他每 4 次），避免停留在旧字形；同时每次刷新都会先重新应用文本颜色、清理已脱离界面的覆盖层并重新扫描托盘，切换输入法（如微软拼音 ↔ 微信输入法）或打开快速设置出现「× / 已禁用输入法」时 Explorer 重建的输入指示会在 250 ms 内重新着色，无需等待 3 秒一次的全量探测。微信输入法圆形徽标按像素重新着色：原图是绿色圆底 + 白色图形，按红色分量区分「圆底」与「白色图形」并保留原始透明边缘；深色背景输出白底黑图形，浅色背景输出黑底白图形，换色时用一层临时快照交叉淡化；只在任务栏托盘范围内的该 `Image` 上叠加，弹窗图标不经过这条路径。退出时恢复原图不透明度与文字前景色并移除全部剪影/着色层。

## 使用

1. 从 GitHub Actions 在线构建产出的 Release 页面下载最新包：
   https://github.com/wakeup-pig/TrayWhite/releases/tag/build-latest
   （`TrayWhite-Windows-x64.zip`，或单独下载 `TrayWhite.exe` 与 `TrayWhiteExplorerAdapter.dll`）
2. 解压到任意文件夹（两个文件必须在同一目录），双击 `TrayWhite.exe`。
3. 右键托盘中的 `TW` 图标可切换模式、开关「开机自启动」、隐藏托盘图标或退出；隐藏后再次运行 EXE 可重新显示图标。
4. 退出后可直接删除或替换文件夹中的程序文件。

日志：`%LOCALAPPDATA%\TrayWhite\traywhite.log`

## 在线构建

本仓库不要求本机安装 Visual Studio、CMake 或其他开发工具。每次推送到 `recovery/simple` 分支（或 `main` / `recovery/native-clock-run81`）都会由 GitHub Actions 的 Windows 运行器自动编译并发布到 `build-latest` Release：

- `TrayWhite.exe`
- `TrayWhiteExplorerAdapter.dll`
- `TrayWhite-Windows-x64.zip`
- `TrayWhite.exe.sha256`
- `build.log`（编译日志）

构建前会从 Microsoft 符号服务器读取与运行器 `taskbar.dll` 匹配的 PDB 并生成内部偏移头文件 `src/taskbar_symbols.generated.h`（`tools/check_taskbar_symbols.ps1`）；若符号不匹配则生成关闭状态的占位文件，适配器不做任何修改。

## 注意

- 适配器依赖 Explorer 内部 XAML 结构，仅针对 Windows 11 的目标布局；Windows 大版本更新后可能需要重新验证。
- 若程序被强制结束（任务管理器结束进程、崩溃），下次启动会清理遗留的着色覆盖层并恢复对应托盘图标的可见性，不会留下图标消失的问题。
- CI 编译成功只代表构建通过，颜色效果请以实际桌面背景切换为准。
