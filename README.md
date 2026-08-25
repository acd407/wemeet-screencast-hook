# wemeet-screencast-hook

解决 niri/Wayland 下 flatpak 腾讯会议共享屏幕时 `Start` 早于 `SelectSources` 响应到达，导致 portal 以 `Sources not selected` 拒绝、无法共享屏幕的问题。

与 [wemeet-xdp-compat](https://github.com/DoraemonMax/wemeet-xdp-compat)（修改 `xdg-desktop-portal` 服务端源码）不同，本项目在**客户端**用 `LD_PRELOAD` 劫持 libdbus，无需替换或冻结系统 portal 包。

## 原理

腾讯会议（`libscreen_share_module.so` 的 `WaylandScreenCastHelper`）通过 QtDBus 调用 portal ScreenCast，底层走 libdbus-1。调用顺序为：

1. `CreateSession`
2. `SelectSources`（同步发出，但响应通过 `org.freedesktop.portal.Request` 的 `Response` 信号**异步**返回）
3. `Start`（在 `SelectSources` 响应返回前就发出）
4. `OpenPipeWireRemote`

stock `xdg-desktop-portal` 在 `SelectSources` 尚未完成时就收到 `Start`，会返回 `Sources not selected`，共享无法开始。

本 hook 库拦截 libdbus 的发送函数（`dbus_connection_send_with_reply` 等），做两件事：

- 检测到发往 portal 的 `SelectSources` 方法调用时，标记“源选择进行中”；
- 检测到 `Start` 方法调用且源选择尚未完成时，阻塞当前线程并驱动 D-Bus 消息分发（`dbus_connection_read_write_dispatch`），直到收到 `SelectSources` 的 `Response`（code=0）后才真正把 `Start` 发送出去。

这样 portal 收到 `Start` 时源已经选好，`Start` 正常返回 capture stream。

## 依赖

- `cc` / `gcc`
- `pkg-config`
- libdbus-1 开发头文件（Debian/Arch：`libdbus-1-dev` / `dbus`）

## 构建

```bash
make
```

产物为 `libwemeet-screencast-hook.so`。

## 使用（flatpak 腾讯会议）

### 临时运行

```bash
HOOK_DIR="$HOME/.local/share/wemeet-screencast-hook"
mkdir -p "$HOOK_DIR"
cp libwemeet-screencast-hook.so "$HOOK_DIR/"

flatpak run \
  --filesystem="$HOOK_DIR:ro" \
  --env=LD_PRELOAD="$HOOK_DIR/libwemeet-screencast-hook.so" \
  com.tencent.wemeet
```

### override（持久生效）

```bash
HOOK_DIR="$HOME/.local/share/wemeet-screencast-hook"

flatpak override --user \
  --filesystem="$HOOK_DIR:ro" \
  --env=LD_PRELOAD="$HOOK_DIR/libwemeet-screencast-hook.so" \
  com.tencent.wemeet

flatpak override --user --show com.tencent.wemeet
```

### 调试日志

```bash
flatpak run \
  --filesystem="$HOOK_DIR:ro" \
  --env=LD_PRELOAD="$HOOK_DIR/libwemeet-screencast-hook.so" \
  --env=WEMEET_SCREENCAST_HOOK_DEBUG=1 \
  com.tencent.wemeet
```

日志会以 `[wemeet-screencast-hook]` 前缀输出到 stderr。

## 验证记录（真实腾讯会议）

### dbus-monitor 观测的时序（秒.微秒）

在 niri/Wayland 下用本 hook 启动腾讯会议并共享屏幕，`dbus-monitor` 捕获的时序：

```
37.344  CreateSession
37.392  CreateSession Response (code=0)
37.418  SelectSources
38.114  SelectSources Response (code=0)     <- 源选择完成
38.215  Start                               <- 在 SelectSources 响应之后才发送
38.263  Start Response (code=0, streams=node139)
38.426  OpenPipeWireRemote
```

### hook 内部时间戳（证明 Wemeet 提前发送 Start）

hook 在**拦截到 Wemeet 试图发送 Start 的那一刻**记录时间戳（monotonic 毫秒）。这直接证实 Wemeet 确实在 `SelectSources` 的 `Response` 之前就试图发送 `Start`：

```
mono=8564158  SelectSources sent
mono=8564160  Start attempted, waiting for select sources response   <- 提前 ~586ms
mono=8564746  Request.Response code=0 (select sources completed)      <- Response 才到
mono=8564796  forwarding Start (sources selected)
```

- `Start attempted`（8564160）比 `SelectSources` 的 `Response`（8564746）**早 586ms**。
- Wemeet 在发出 `SelectSources` 后 **2ms 内**就试图发送 `Start`，而源选择（用户选择窗口）耗时数百毫秒。
- 没有 hook 时，这个 `Start` 会先于 `SelectSources` 的 `Response` 到达 portal，触发 `Sources not selected`。
- hook 将这 586ms 的提前量补上，把 `Start` 推迟到 `Response` 之后才发送（`forwarding Start` 晚于 `Response` 50ms）。

### hook 调试日志同步确认

```
[wemeet-screencast-hook] SelectSources sent, marking pending
[wemeet-screencast-hook] waiting for SelectSources response
[wemeet-screencast-hook] Request.Response code=0        <- SelectSources 完成
[wemeet-screencast-hook] forwarding Start after sources selected
```

`Start` 严格排在 `SelectSources` 的 `Response` 之后，且返回了 `streams`，随后 `OpenPipeWireRemote` 正常调用，屏幕共享成功建立。

## 局限性

- hook 假设屏幕共享按 `CreateSession → SelectSources → Start` 串行进行；任意 `Request.Response`（code=0）都会被视为源选择完成。
- 在等待 `SelectSources` 响应期间，调用 `Start` 的线程会阻塞（上限 60 秒）。这是有意为之，用于把 `Start` 推迟到源选好之后。
- 仅在客户端生效，不修改也不依赖被冻结的 `xdg-desktop-portal` 包。
