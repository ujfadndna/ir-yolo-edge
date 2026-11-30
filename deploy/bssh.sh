#!/bin/bash
# 板端 ssh 包装：dropbear 2019.78 只出 ssh-rsa 主机密钥；公钥被无视 → SSH_ASKPASS 密码通道
# 用法: bash deploy/bssh.sh "<remote cmd>"   或   bash deploy/bssh.sh   (交互 shell)
export SSH_ASKPASS_REQUIRE=force
export SSH_ASKPASS="C:/Users/21181/.ssh/iryl_askpass.bat"
export DISPLAY="none:0"
exec ssh -o StrictHostKeyChecking=no -o HostKeyAlgorithms=+ssh-rsa -o PubkeyAuthentication=no -o PreferredAuthentications=password -o ConnectTimeout=10 -o NumberOfPasswordPrompts=1 root@192.168.1.100 "$@"
