#!/usr/bin/env bash
set -euo pipefail

server_name=csp-paletea-drawpile-server
service="$server_name.service"
install_dir="/usr/local/lib/$server_name"
config_dir="/etc/$server_name"
config="$config_dir/server.env"
script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
binary="$script_dir/$server_name"
installed_binary="$install_dir/$server_name"

if [[ $(uname -s) != Linux || ! -d /run/systemd/system ]]; then
    printf '请在以 systemd 启动的 Linux 系统上运行此向导。\n' >&2
    exit 1
fi

admin=()
if (( EUID != 0 )); then
    admin=(sudo)
fi

read_number() {
    local label=$1 current=$2 limit=$3 value
    while true; do
        read -r -p "$label [$current]：" value >&2 || return 1
        value=${value:-$current}
        if [[ $value =~ ^[1-9][0-9]{0,4}$ ]] && (( value <= limit )); then
            printf '%s\n' "$value"
            return
        fi
        printf '请输入 1 到 %s 之间的整数。\n' "$limit" >&2
    done
}

port=27750
max_rooms=4
if [[ -r $config ]]; then
    while IFS='=' read -r key value; do
        case "$key" in
            PORT) port=$value ;;
            MAX_ROOMS) max_rooms=$value ;;
        esac
    done < "$config"
fi

printf 'CSP 茶绘服务端安装与配置\n'
port=$(read_number 'TCP 端口' "$port" 65535)
max_rooms=$(read_number '最大同时房间数' "$max_rooms" 256)
printf '应用设置会启动服务。若服务正在运行，重启会清空当前房间并断开玩家。\n'
read -r -p '继续安装并应用设置？[y/N] ' answer
[[ $answer == [yY] ]] || exit 0

tmp_dir=$(mktemp -d)
trap 'rm -rf -- "$tmp_dir"' EXIT

if [[ ! -f $binary && -f $script_dir/src/server/main_server.cpp ]]; then
    if ! command -v cmake >/dev/null || ! command -v g++ >/dev/null || ! command -v make >/dev/null; then
        printf '源码构建需要 CMake、g++ 和 make。Ubuntu 上可运行 sudo apt install cmake build-essential。\n' >&2
        exit 1
    fi
    cmake -S "$script_dir" -B "$tmp_dir/build" -DCMAKE_BUILD_TYPE=Release
    cmake --build "$tmp_dir/build" --target CSPPaleteaServer --parallel 2
    binary="$tmp_dir/build/bin/$server_name"
fi

if [[ ! -f $binary ]]; then
    binary="$installed_binary"
fi
if [[ ! -x $binary ]] || ! "$binary" --help >/dev/null; then
    printf '无法运行服务端。请使用与当前 Linux 系统及 CPU 架构匹配的可执行文件。\n' >&2
    exit 1
fi

printf 'PORT=%s\nMAX_ROOMS=%s\n' "$port" "$max_rooms" > "$tmp_dir/server.env"
cat > "$tmp_dir/$service" <<'UNIT'
[Unit]
Description=CSP Paletea drawing server

[Service]
Type=exec
DynamicUser=yes
AmbientCapabilities=CAP_NET_BIND_SERVICE
CapabilityBoundingSet=CAP_NET_BIND_SERVICE
EnvironmentFile=/etc/csp-paletea-drawpile-server/server.env
ExecStart=/usr/local/lib/csp-paletea-drawpile-server/csp-paletea-drawpile-server --port ${PORT} --max-rooms ${MAX_ROOMS}
Restart=on-failure
RestartSec=2s

[Install]
WantedBy=multi-user.target
UNIT

"${admin[@]}" install -d -m 0755 "$install_dir" "$config_dir"
if [[ $binary != "$installed_binary" ]]; then
    "${admin[@]}" install -m 0755 "$binary" "$installed_binary"
fi
"${admin[@]}" install -m 0644 "$tmp_dir/server.env" "$config"
"${admin[@]}" install -m 0644 "$tmp_dir/$service" "/etc/systemd/system/$service"
"${admin[@]}" systemctl daemon-reload
"${admin[@]}" systemctl restart "$service"
"${admin[@]}" systemctl enable "$service"
printf '\n已应用配置。客户端地址为 服务器 IP 或域名:%s，最多同时开 %s 个房间。\n' "$port" "$max_rooms"
printf '如需从外网连接，请在防火墙或云安全组中允许 TCP %s。\n' "$port"
"${admin[@]}" systemctl status "$service" --no-pager
