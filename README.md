# CSP-Paletea（CSP茶绘）

Clip Studio Paint 茶绘插件，支持局域网 / 异地组网和自建服务器开房。

## 安装与使用

### 前置插件（必装）

本插件需要前置插件 **[CSP 流畅调色（ClipStudioPaint-Smooth-Color-Adjustment）](https://github.com/MMmmmoko/ClipStudioPaint-Smooth-Color-Adjustment)** 来解锁插件运行环境，请先前往其 Releases 页面下载并按说明安装。

### 安装插件
0.下载插件 **[Releases页](https://github.com/yuanjiling/CSP-Paletea/releases)**
1. 将 `CSPPaleteaPlugin.dll` 放到 CSP 安装目录的 `PlugIn\PAINT\` 下（也可以直接把整个 `PlugIn` 文件夹复制到 `CLIP STUDIO PAINT` 目录）。
2. 打开 CSP，通过顶部菜单「滤镜 → CSP茶绘」或快捷键 `Ctrl+Shift+D` 打开茶绘面板。

### 联机方式

- **异地组网**：在「创建房间」中选择「本机」建房，复制生成的地址（`IP:端口`）发给对方加入即可。
- **服务器开房**：在「创建房间」中选择「服务器」，填写服务器地址（`IP或域名:端口`）建房，把复制出的 `服务器:端口/房间号` 发给对方。房主离开时可选「暂退（保留房间）」或「关闭房间」，暂退后重新进入原房间号会自动恢复房主权限（应该需要保持同名）。

### 图层同步说明

- 矢量、3D、文字图层等非栅格图层依然可以在本地正常使用，但不支持实时同步。
- 栅格化图层后会自动同步到房间；其中 **3D 图层**需要在栅格化后把图层名里的 `3D` 删掉才会同步。

> 遇到异常可查看日志：`%TEMP%\CSPPaletea.log`

## 自建服务器（可选）

### Windows

1. 将 `start-csp-paletea-drawpile-server.cmd` 和 `csp-paletea-drawpile-server.exe` 放在同一目录，双击 `.cmd` 运行。
2. 按窗口提示输入 TCP 端口和最大同时房间数（直接回车使用默认值 `27750` 和 `4`，房间数支持 `1`–`256`）。
3. 保持窗口开启即可运行服务端，按 `Ctrl+C` 停止。其他人在插件里填写这台电脑的 `IP或域名:端口` 即可连接（需要时请在 Windows 防火墙中放行对应 TCP 端口）。

也可以在终端里直接启动：

```bat
csp-paletea-drawpile-server.exe --port 27750 --max-rooms 4
```

### Ubuntu / Linux

1. 解压服务端包，在解压目录打开终端，运行安装向导：

   ```bash
   bash install-csp-paletea-drawpile-server.sh
   ```

2. 按提示设置 **TCP 端口**（默认 `27750`）和**最大同时房间数**（默认 `4`，可填 `1`–`256`），回车保留括号内的默认值，输入 `y` 确认。安装需要管理员权限，完成后会自动启动服务并设置开机自启。
3. 在茶绘插件里填写服务器的 `IP或域名:端口`。如需公网访问，请在服务器防火墙或云安全组放行所选 TCP 端口。

后续管理与排查：

- **修改配置**：重新运行一次向导即可（会自动带出当前配置）。应用后服务会重启，现有房间会清空、在线玩家会断开。
- **停止 / 启动服务**（停止后在线玩家会断开、当前房间会清空）：

  ```bash
  sudo systemctl stop csp-paletea-drawpile-server
  sudo systemctl start csp-paletea-drawpile-server
  ```

- **查看状态与日志**：

  ```bash
  systemctl status csp-paletea-drawpile-server
  sudo journalctl -u csp-paletea-drawpile-server -n 50 --no-pager
  ```

---

*致谢：感谢 [ClipStudioPaint-Smooth-Color-Adjustment](https://github.com/MMmmmoko/ClipStudioPaint-Smooth-Color-Adjustment) 提供的插件运行环境与编译依赖（如需自行编译，请另行获取该仓库并通过环境变量 `CSP_SMOOTH_COLOR_ROOT` 指定路径）。*
