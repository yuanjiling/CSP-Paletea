# CSP-Paletea（CSP茶绘）

Clip Studio Paint 多人实时茶绘插件，支持局域网 / 异地组网直连，也支持连到自建服务器持续开房。

## 使用方法

1. 关闭 Clip Studio Paint，将 `CSPPaleteaPlugin.dll` 放到 CSP 的 `PlugIn\PAINT\` 目录（或直接运行 `install_to_csp.bat`）。
2. 重启 CSP，通过「窗口 → 茶绘面板」、「滤镜 → CSP茶绘」或快捷键 `Ctrl+Shift+D` 打开面板。
3. **本机直连**：在「创建房间」选「本机」建房，复制地址（`IP:端口`）发给对方加入即可。
4. **服务器开房**：在「创建房间」切到「服务器」，填写服务器地址（`IP/域名:端口`）建房，把复制出的 `服务器:端口/房间号` 发给对方。房主离开时可选「暂退（保留房间）」或「关闭房间」，暂退后重新进入原房间号会自动恢复房主权限。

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

需要调整设置时，再运行一次向导即可。向导会带出已保存的值。应用后服务会重启，当前房间会清空，在线玩家会断开。

如果曾用早期向导安装过茶绘服务，先确认 `csp-paletea-server.service` 确实属于旧版茶绘，再停用它，释放当前端口。安装新版时可重新输入原来的端口和房间数。

```bash
systemctl status csp-paletea-drawpile-server
sudo journalctl -u csp-paletea-drawpile-server -n 50 --no-pager
```

#### 制作分发包

在目标 Linux 环境下构建服务端。Ubuntu 的源码构建环境可通过 `sudo apt install cmake build-essential` 安装。

```bash
cmake -S . -B build-server -DCMAKE_BUILD_TYPE=Release
cmake --build build-server --target CSPPaleteaServer --parallel 2
tar -czf csp-paletea-drawpile-server-linux.tar.gz install-csp-paletea-drawpile-server.sh -C build-server/bin csp-paletea-drawpile-server
```

分发包包含脚本和预编译服务端，安装者无需编译工具。请按目标 CPU 架构分别打包，并在计划支持的最旧 Linux 发行版上构建和验证。也可以从源码目录直接运行同一个向导，脚本会调用 CMake 构建服务端。

### 生成完整分发目录

在 Windows 上运行 `package_release.bat`，构建并生成 `dist/release`。其中 `server-linux` 提供 Ubuntu 单文件安装包，`server-windows` 提供 Windows 服务端和双击启动脚本，插件位于 `PlugIn/PAINT/CSPPaleteaPlugin.dll`。安装插件时，先关闭 CSP，再将整个 `PlugIn` 文件夹复制粘贴到 `CLIP STUDIO PAINT` 目录下。Linux 单文件包会在目标机器上编译，并在 Ubuntu 缺少编译工具时询问是否安装。

---

*CSP 宿主接入参考了 [ClipStudioPaint-Smooth-Color-Adjustment](https://github.com/MMmmmoko/ClipStudioPaint-Smooth-Color-Adjustment)，如需自行编译插件请另行获取该仓库并通过 `CSP_SMOOTH_COLOR_ROOT` 指定路径。*
