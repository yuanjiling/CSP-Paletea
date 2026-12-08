# CSP-Paletea（CSP茶绘）

Clip Studio Paint 多人实时茶绘插件，支持局域网 / 异地组网直连 / 服务器开房。

## 使用方法

1. 关闭 Clip Studio Paint，将 `CSPPaleteaPlugin.dll` 放到 CSP 的 `PlugIn\PAINT\` 目录。
2. 重启 CSP，通过「滤镜 → CSP茶绘」或快捷键 `Ctrl+Shift+D` 打开面板。
3. **本机直连**：在「创建房间」选「本机」创建房间，复制地址（`IP:端口`）发给对方加入即可。
4. **服务器开房**：在「创建房间」切到「服务器」，填写服务器地址（`IP/域名:端口`）建房，复制地址 `服务器:端口/房间号` 发给对方加入即可。房主离开时可选「暂退（保留房间）」或「关闭房间」，暂退后重新进入原房间号会自动恢复房主权限。

> 遇到异常可查看日志：`%TEMP%\CSPPaletea.log`

## 自建服务器（可选）

### Windows

把 `start-csp-paletea-drawpile-server.cmd` 和 `csp-paletea-drawpile-server.exe` 放在同一目录，双击 `.cmd`。按照窗口提示输入 TCP 端口和最大同时房间数，回车使用默认值 `27750` 和 `4`。房间数可填 `1` 到 `256`。服务端随窗口运行，按 `Ctrl+C` 停止。其他设备可以在茶绘插件里填写这台电脑的 `IP或域名:端口`，需要时在 Windows 防火墙中放行所选的 TCP 端口。

也可以在终端里直接启动：

```bat
csp-paletea-drawpile-server.exe --port 27750 --max-rooms 4
```

分发给其他用户时，把上述 `.cmd` 和 `.exe` 一起压缩即可。两个文件位于构建输出目录。

### Ubuntu / 使用 systemd 的 Linux

解压服务端包，在解压目录打开终端，运行：

```bash
bash install-csp-paletea-drawpile-server.sh
```

按提示设置 **TCP 端口**（默认 `27750`）和**最大同时房间数**（默认 `4`，可填 `1` 到 `256`）。回车保留括号内的值，输入 `y` 确认。安装需要管理员权限，向导会启动服务并设置开机启动。

在茶绘插件里填写服务器的 `IP或域名:端口`。从公网访问时，在服务器防火墙或云安全组放行所选的 TCP 端口。

需要调整设置时，再运行一次向导即可。应用后服务重启。


---

*CSP 宿主接入参考了 [ClipStudioPaint-Smooth-Color-Adjustment](https://github.com/MMmmmoko/ClipStudioPaint-Smooth-Color-Adjustment)，如需自行编译插件请另行获取该仓库并通过 `CSP_SMOOTH_COLOR_ROOT` 指定路径。*
