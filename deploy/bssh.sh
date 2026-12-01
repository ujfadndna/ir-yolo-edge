#!/bin/bash
# 板端 ssh 包装：dropbear 2019.78 只出 ssh-rsa 主机密钥；公钥被无视 → SSH_ASKPASS 密码通道
# 用法: bash deploy/bssh.sh "<remote cmd>"   或   bash deploy/bssh.sh   (交互 shell)
# askpass 双模式（2026-12-01 实测）：Git/MSYS bash 下 Windows ssh 能 exec C:/ 路径的 .bat；
# WSL bash 下必须用 /mnt/c 路径的 .sh（WSL 内核 exec 解析不了 "C:/..."）
export SSH_ASKPASS_REQUIRE=force
if [ "$(uname -o)" = "Msys" ]; then
    export SSH_ASKPASS="C:/Users/21181/.ssh/iryl_askpass.bat"
else
    export SSH_ASKPASS="/mnt/c/Users/21181/.ssh/iryl_askpass.sh"
fi
export DISPLAY="none:0"
exec ssh -o StrictHostKeyChecking=no -o HostKeyAlgorithms=+ssh-rsa -o PubkeyAuthentication=no -o PreferredAuthentications=password -o ConnectTimeout=10 -o NumberOfPasswordPrompts=1 root@192.168.1.100 "$@"
