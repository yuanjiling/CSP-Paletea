CSP 茶绘插件安装说明

前置插件（必装）
本插件需要前置插件「CSP 流畅调色」来解锁 CSP 的插件运行环境，请先前往其 Releases 页面下载并按说明安装：
  https://github.com/MMmmmoko/ClipStudioPaint-Smooth-Color-Adjustment

插件安装
1. 将整个 PlugIn 文件夹复制粘贴到 CLIP STUDIO PAINT 目录下。
2. 打开 CSP，通过顶部栏「滤镜 → CSP茶绘」或直接按 Ctrl+Shift+D 打开茶绘面板。

异地组网
开袋即食

自建服务器
Ubuntu 服务端
将 server-linux 中的 csp-paletea-drawpile-ubuntu-setup.sh 上传到服务器，在上传目录运行：
  bash csp-paletea-drawpile-ubuntu-setup.sh
按提示完成安装。

停止服务：所有玩家断开，当前房间清空。
  sudo systemctl stop csp-paletea-drawpile-server
重启服务：
  sudo systemctl start csp-paletea-drawpile-server

Windows 服务端
打开 server-windows 文件夹，双击 start-csp-paletea-drawpile-server.cmd，按提示设置端口和最大房间数。保持窗口开启即可运行服务端。
