# Anland 通用 Wayland 后端

`anland-wayland` 是独立的 Wayland 合成器。它复用 Zygone 1.4.0 的服务端核心（上游版本 `72b97bc`），通过本仓库的 `libdisplay_producer` 向 Anland APK 提交画面。可直接运行 Wayland 应用，也可让原版 KWin 在其中运行 Plasma。现有 KDE、GNOME、Hyprland 等专用后端可继续单独构建和使用。

| 端点 | Droidspaces 示例 | 用途 |
| --- | --- | --- |
| Anland daemon | `/run/display.sock` | 接收 APK 的显示缓冲区、同步、输入和音频通道 |
| 外层 Wayland | `/run/user/1000/wayland-anland` | KWin 或单独的 Wayland 程序连到此处 |
| 内层 Wayland | `/run/user/1000/wayland-0` | KWin 向 Plasma 应用提供的桌面 |
| PipeWire | `/run/user/1000/pipewire-0` | 同一用户的桌面音频服务 |

## 构建和测试

在 Linux 仓库根目录执行。依赖 CMake、C 编译器、pkg-config、wayland-scanner、wayland-protocols、Wayland Server 1.22 及以上、libxkbcommon、Pixman 和 PipeWire 开发文件。默认 GPU 路径还使用 EGL、GLESv2、GBM 和 libdrm。测试及下列可选模块使用 Wayland Client。Fcitx 5 插件需要 C++20 和 Fcitx5Core 5.1.12 及以上，嵌套剪贴板需要包含 `ext-data-control-v1.xml` 的 wayland-protocols。

```sh
cmake -S . -B build-wayland -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_INSTALL_PREFIX=/opt/anland-wayland -DCMAKE_INSTALL_LIBDIR=lib \
  -DANLAND_BUILD_WAYLAND=ON -DANLAND_WAYLAND_FCITX5=ON \
  -DANLAND_WAYLAND_NESTED_CLIPBOARD=ON -DBUILD_TESTING=ON
cmake --build build-wayland --parallel
ctest --test-dir build-wayland --output-on-failure
```

根工程默认关闭 `ANLAND_BUILD_WAYLAND`。只需基础后端时可省略 Fcitx 和嵌套剪贴板选项。构建纯 CPU 版本用 `-DANLAND_WAYLAND_GLES=OFF`。可执行程序位于 `build-wayland/producers/wayland/anland-wayland`。

测试在临时目录创建私有 daemon、模拟消费端和 Wayland 套接字。显示测试涵盖缓冲区轮转、裁剪、透明度、七档缩放、空闲、旋转、帧确认及重连。GPU 测试在没有合适的 EGL 或 GBM 设备时可跳过。`aw_gl_test --ubwc` 需要高通压缩格式支持，用独立 EGL 上下文写入底层和两个半透明图层，逐像素核对 GLES 和 CPU 结果。返回 77 表示设备不具备测试条件。

音频测试需要 Python 3、dbus-run-session、PipeWire、pw-dump、支持原始采样和采样计数的 pw-cat，以及支持 policy 配置的 WirePlumber。它创建独立音频图，用合成样本校验双向 PCM、设备晚启动和重连，测试进程关闭 RTKit，不连接物理音频设备。

## 单独启动

确认目标 daemon 上没有其他生产端。第二个生产端会挤掉已有会话。显式传入 `--anland-socket` 可限制重连目标，省略时优先使用 `ANLAND_SOCKET`。两者都未指定时才自动查找。

```sh
build-wayland/producers/wayland/anland-wayland \
  --socket wayland-anland --anland-socket /run/display.sock \
  --renderer auto --scale 150 --stats
```

在同一 Linux 用户的另一个终端运行 `WAYLAND_DISPLAY=wayland-anland wayland-info`，或以同样方式启动单个 Wayland 应用。进入完整桌面后，在桌面中启动的程序继承 KWin 的内层显示。避免将外层显示写入全局登录环境。

- `--scale` 接受 50 到 400 的整数百分比。150% 时，3392 × 2400 输出对应 2261 × 1600 逻辑尺寸。支持分数缩放的应用可以较高分辨率绘制。
- `--renderer auto` 优先用 GLES。严格验证 GPU 时使用 `--renderer gles`。指定设备用 `--render-node`。共享内存窗口可上传纹理，单平面线性 XRGB8888 和 ARGB8888 客户端缓冲区可导入 EGL。输出端支持原生 Fence，无法导出时同步完成绘制。当前仍会执行合成，尚未实现多层直通。
- `--ubwc` 在 EGL 和 GBM 同时支持的设备上额外公布高通单平面压缩 XR24 和 AR24 输入。启动日志显示 `UBWC inputs: enabled` 表明允许客户端使用该格式，实际选择由客户端决定。其他设备保留线性格式。CPU 回退通过 GBM 解压，Android 输出缓冲区仍为线性布局。
- 构建环境提供 `color-management-v1.xml` 时支持 `wp_color_manager_v1` 的 SDR 子集，采用 sRGB 原色和 Gamma 2.2，白色参考亮度为 80 cd/m²。未实现 HDR 或广色域转换。
- 新版 APK 与后端协商成功后，日志会出现 `idle without keepalive`。画面没有更新时，后端停止提交帧，直到客户端或输入带来新内容。光标闪烁、时钟和动画仍可触发更新。旧版 APK 或指定 `--legacy-keepalive` 时每两秒提交一次保活帧。断开和重新打开 APK 时保留 Wayland 客户端。
- 默认跟随消费端刷新率。收到输入后，每四个刷新周期最多允许一帧提前半个周期，下一帧仍按原节拍调度。`--fixed-pacing` 可关闭提前提交。`--max-fps 60` 可同时限制提交频率和客户端看到的刷新率，实际限帧时关闭提前提交。
- 键盘使用 XKB。触摸屏默认发送多点触控，`--touchpad` 以触控板模式启动。运行时可四指轻点切换模式。支持相对鼠标、指针约束和 tablet-v2。应用未绑定数位笔协议时可回退到鼠标事件。
- 默认允许笔和手指同时操作。绘画时可加 `--palm-rejection` 启用 Zygone 的防误触逻辑。笔进入感应范围后会取消当前触摸并屏蔽新的手指输入，包括触摸屏模拟的触控板手势。笔离开后可重新落指。若没有收到离开事件，最后一次感应报告满一秒后也会恢复。此选项只影响本后端。

### 帧提交和同步

合成器为每个输出槽记录尚未绘制的区域。一次越界的损伤请求只扩大本次重绘范围。只申请帧回调且无画面变化的客户端按刷新节奏收到回调，无需轮转 Android 缓冲区。老消费端仍按需保活。

GLES 路径按 `wl_buffer` 的生命周期最多缓存 16 个 EGLImage。每次重新挂载仍会检查写入依赖并重新绑定纹理。未完成的写入交给 Wayland 事件循环等待。合成器持有正在读取的输入，直到 GPU 读取结束。销毁缓冲区或断开显示连接会清理相应的缓存。

消费端普通连接接口保留原来的单字选槽和 5 秒超时。新 APK 在主显示连接时显式声明 `DISPLAY_CAPABILITY_IDLE_WAIT` 和 `DISPLAY_CAPABILITY_FRAME_EVENTS`，由生产端按需启用，保留原有五个 HELLO 描述符。日志中 `queue events` 表示队列确认与下一槽分开传递，`legacy rotation` 表示兼容旧协议。首个目标仍由 eventfd 通知，后续在原 Fence 通道接收队列结果、槽号及可选 acquire fence。GLES 可把依赖交给 GPU，CPU 路径异步等候，未改写的槽把原依赖传回消费端。

`wl_surface.frame` 允许客户端绘制下一帧。新协议在 APK 排队成功和本次绘制均完成之后发送软件估计的 `wp_presentation` 反馈。排队失败、断线和未采用的内容会收到丢弃通知。反馈不带硬件时间、垂直同步或零拷贝标志，无法据此计算物理屏幕延迟。

## 性能复测

在启用测试的构建中手动编译 `aw_bench`。程序启动独立的 daemon、合成器和模拟消费端，使用 32 × 32 像素色块标记每次输入。

```sh
cmake --build build-wayland --target aw_bench
build-wayland/producers/wayland/tests/aw_bench build-wayland/display_daemon \
  build-wayland/producers/wayland/anland-wayland --dmabuf --stats --frame-events \
  --width 3392 --height 2400 --hz 120 --frames 360 --period 2 --jitter --idle-ms 7000
```

使用 `--dmabuf` 测试线性 DMA-BUF 客户端和 GLES 输出，换成 `--gbm` 则使用共享内存客户端和 GLES 输出。两者都省略时使用 CPU 路径。`--frame-events` 要求新协议，省略时使用旧的选槽机制。可用 `--fixed-pacing` 对照固定节拍，或用 `--producer-max-fps 60` 测试限帧。

- `input_to_pixel` 统计从注入模拟输入到消费端等待 Fence 并读到对应色块的时间。检查 `matched` 和 `missed`，未匹配的输入不计入该延迟分位数。测试不包含 Android 触摸采样、SurfaceFlinger 和屏幕扫描。
- `idle` 行的 `submissions` 是合成器在静止测试段提交的帧数。`compositor_cpu_pct` 以单个 CPU 核心为 100%，无法直接换算为整机功耗。
- 实际会话开启 `--stats` 后，`acked` 在新协议中统计 Android 排队成功，旧协议中统计下一槽到达。两种协议的 `flip_to_ack_mean_us` 终点不同，不应直接相减来估算延迟收益。`feedback_mean_us` 统计从开始处理提交到发送软件反馈的时间。
- `idle` 统计保活提交，`callback_only` 统计只回复回调的刷新周期，`advances` 统计提前提交。`paint_pixels_interval` 是两次报告之间的绘制区域总像素数。`frame_wait_mean_us` 和 `frame_wait_max_us` 记录待绘制帧到开始提交的等待时间。
- `input_imports` 和 `input_reuses` 分别统计 EGLImage 创建和复用，`dmabuf_uploads` 统计 DMA-BUF 转上传，`finishes` 统计绘制中同步完成次数。`writer_waits` 统计未完成的客户端写入，`gpu_waits` 和 `deferred_waits` 分别统计 Android 目标缓冲区的 GPU 等待和事件循环等待次数。

## 在 Droidspaces 中运行原版 Plasma

[示例单元](contrib/droidspaces/anland-wayland.service) 和 [桌面服务配置](contrib/droidspaces/20-anland-wayland.conf) 对应 Ubuntu arm64 容器、用户 Gold、UID 1000、原版 KWin 和已安装的 Fcitx 5。其他环境请调整用户、路径、UID 和插件目录。示例使用上面的完整构建选项。安装前备份同名文件、桌面配置和容器配置，更新运行中的二进制时先安装到临时目录并以重命名替换。

示例使用 `Slice=user-1000.slice` 让合成器与桌面处于同一用户分组，保留系统默认 CPU、GPU 调频和温控。此配置启用 `--ubwc` 和原版 KWin 的 `KWIN_USE_OVERLAYS=1`。满足条件时，KWin 将应用分配给单独的 Wayland 子表面，外层仍通过 GLES 合成到一个 Android 输出。若特定驱动或应用显示异常，可分别移除这两个选项进行对照。分层收益取决于实际窗口遮挡、格式和变换。

1. 在 Droidspaces 启用 Anland 和 GPU 访问，关闭额外的 PulseAudio 配置。移除原先指向 Zygone 的绑定挂载和 `PULSE_SERVER` 覆盖。将指向 `/run/zygone/speaker` 的 PipeWire 配置移到备份目录。
2. 在容器中安装构建产物和服务配置。以下命令适用于首次安装，要求容器内已有 `desktop-session.service` 和 `/usr/bin/wayland-info`。

```sh
sudo cmake --install build-wayland --strip
base=producers/wayland/contrib/droidspaces
sudo install -Dm644 "$base/anland-wayland.service" /etc/systemd/system/anland-wayland.service
sudo install -Dm644 "$base/20-anland-wayland.conf" /etc/systemd/system/desktop-session.service.d/20-anland-wayland.conf
sudo systemctl daemon-reload
sudo systemd-analyze verify anland-wayland.service desktop-session.service
```

3. 在 `/etc/droidspaces-desktop.conf` 中设置 `DESKTOP=kde` 和 `DISPLAY_BACKEND=anland-wayland`。桌面服务会先启动合成器，再运行原有的 `startplasma-wayland`。若启用开机启动，启用原有的 `desktop-session.service` 即可。保存工作后，在下一次容器启动时生效。从 Droidspaces 的容器入口打开 Anland。
4. 运行 `systemctl status anland-wayland desktop-session` 检查服务。启用 `--stats` 后，用 `sudo systemctl kill --kill-whom=main --signal=SIGUSR1 anland-wayland.service` 请求统计，随后用 `sudo journalctl -u anland-wayland -b -n 30` 查看。

回退时先退出桌面，把新单元和桌面服务附加配置移出 systemd 搜索路径，恢复原来的桌面、PipeWire 和容器配置，再运行 `systemctl daemon-reload`。挂载变更需要下次启动容器才生效。私有库位于 `/opt/anland-wayland`，专用后端可继续使用各自的库。

### 声音

通用后端默认在当前用户的 PipeWire 实例上注册 `anland-speaker` 和 `anland-mic`。APK 重连时只更换音频套接字，保留音频设备。麦克风输入受 Android 端权限和开关控制。使用 `--no-audio` 或 `ANLAND_DISABLE_AUDIO=1` 可关闭两者。

在桌面用户的终端执行以下检查。

```sh
systemctl --user is-active pipewire pipewire-pulse wireplumber
wpctl status
pactl get-default-sink
pactl get-sink-mute anland-speaker
```

如果只显示 `auto_null`，检查生产端与用户服务是否使用同一个 `XDG_RUNTIME_DIR`、是否加载本次构建的 `libdisplay_producer.so`，以及是否禁用了音频。设备存在时可在 Plasma 选择 **Anland remote speaker**。空闲时显示 `SUSPENDED` 属于正常状态，播放期间应切换到 `RUNNING`。

APK 默认在最后一包 PCM 后约 1.5 秒停止播放流，收到下一包时恢复。开启音频保活会让播放流持续运行。

### 剪贴板和输入法

直接客户端使用 `wl_data_device` 和 `text-input-v3`。与 Android 交换的内容限于 UTF-8 纯文本，单次上限 1 MiB。带 KDE 密码管理器提示的选择不会主动发送给 Android。未标记的文本仍会同步。跨端未实现文件、图片和拖放。

示例服务通过 `--nested-clipboard /run/user/1000/wayland-0` 连接内层 KWin 的 `ext-data-control-v1`。仅在同一用户的嵌套合成器拥有键盘焦点时连接，忽略绑定时已有的桌面选择和鼠标主选择。APK 连接时可能主动发送 Android 当前剪贴板。若内层显示名称不同，请调整该路径。若要关闭跨端剪贴板，用 `--no-clipboard` 替换整个 `--nested-clipboard PATH` 参数。

`--ime-fcitx /usr/bin/fcitx5` 与可选插件配合，把 Android 已提交文本交给 KWin 启动的 Fcitx 5。需要在 Plasma 中选用 Fcitx 5 作为虚拟键盘，确认其进程由 KWin 启动。插件通过 `ANLAND_FCITX_DISPLAY` 连接外层，保留原有键盘布局。未集成输入法的 X11 应用可能无法收到文本。直接连接的旧客户端也可尝试 `--ime-keys`。当前不转发 Android 预编辑文本。

### 可选的 KGSL GLX 兼容措施

在部分 KGSL Mesa 构建中，GLX 客户端将线性 modifier 误写为 1274，导致 Xwayland 创建 DRI3 pixmap 时报 `BadAlloc`。仅在确认相同问题后，在目标架构编译 [兼容库](contrib/droidspaces/kgsl-linear.c)，并对受影响的单个程序使用 [anland-glx](contrib/droidspaces/anland-glx)。

```sh
base=producers/wayland/contrib/droidspaces
cc -shared -fPIC -O2 "$base/kgsl-linear.c" -o kgsl-linear.so -ldl
sudo install -Dm755 kgsl-linear.so /opt/anland-wayland/lib/kgsl-linear.so
sudo install -Dm755 "$base/anland-glx" /usr/local/bin/anland-glx
anland-glx glxgears
```

该封装仅为指定程序设置 `LD_PRELOAD`。修复或更换 Mesa 后可直接移除封装。KWin、Xwayland 和其他应用无需全局预加载。
