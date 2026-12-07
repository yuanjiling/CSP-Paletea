# CSP-Paletea（CSP茶绘）

Clip Studio Paint 多人实时茶绘插件，支持局域网 / 异地组网直连，也支持连到自建服务器持续开房。

## 使用方法

1. 关闭 Clip Studio Paint，将 `CSPPaleteaPlugin.dll` 放到 CSP 的 `PlugIn\PAINT\` 目录（或直接运行 `install_to_csp.bat`）。
2. 重启 CSP，通过「窗口 → 茶绘面板」、「滤镜 → CSP茶绘」或快捷键 `Ctrl+Shift+D` 打开面板。
3. **本机直连**：在「创建房间」选「本机」建房，复制地址（`IP:端口`）发给对方加入即可。
4. **服务器开房**：在「创建房间」切到「服务器」，填写服务器地址（`IP/域名:端口`）建房，把复制出的 `服务器:端口/房间号` 发给对方。房主离开时可选「暂退（保留房间）」或「关闭房间」，暂退后重新进入原房间号会自动恢复房主权限。

> 遇到异常可查看日志：`%TEMP%\CSPPaletea.log`

## 自建服务器（可选）

- **Windows**：
  ```bat
  CSPPaleteaServer.exe --port 27750
  ```
- **Linux**：
  ```bash
  g++ -std=c++17 -O2 -pthread -Iinclude \
    src/core/protocol.cpp src/core/canvas_engine.cpp \
    src/core/room_server.cpp src/core/multi_room_server.cpp \
    src/server/main_server.cpp -o csp_paletea_server
  ./csp_paletea_server --port 27750
  ```

---

*CSP 宿主接入参考了 [ClipStudioPaint-Smooth-Color-Adjustment](https://github.com/MMmmmoko/ClipStudioPaint-Smooth-Color-Adjustment)，如需自行编译插件请另行获取该仓库并通过 `CSP_SMOOTH_COLOR_ROOT` 指定路径。*
