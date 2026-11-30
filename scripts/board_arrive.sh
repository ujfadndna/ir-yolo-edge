#!/bin/bash
# 板子到位一键执行（协作点①后唯一命令）: 发现 IP → 打包 → scp → 板上冒烟 → A4 判定
# 用法: bash scripts/board_arrive.sh [网段，默认 192.168.1.0/24]
set -e
NET="${1:-192.168.1.0/24}"
echo "== 1/4 发现板子 =="
IP=$(python scripts/find_board.py --net "$NET" | grep -oP 'BOARD_GUESS=\K[0-9.]+') || { echo "BOARD_NOT_FOUND（未上电/未插网线）"; exit 1; }
echo "BOARD_IP=$IP"
echo "== 2/4 打包 =="
bash deploy/prepare_board_kit.sh >/dev/null
echo "== 3/4 部署 =="
# 板端 dropbear 2019.78：公钥认证被无视（ed25519/RSA/ECDSA 均实测），脚本化访问走 deploy/bssh.sh（SSH_ASKPASS 密码通道；板无 sftp-server → tar-over-ssh）
B="bash $PWD/deploy/bssh.sh"
echo "== 3/4 部署（tar-over-ssh） =="
tar -C deploy -cf - board_kit | $B "cd /root && rm -rf board_kit && tar -xf - && chmod +x board_kit/ir_infer board_kit/board_smoke.sh" >/dev/null
echo "== 4/4 板上冒烟（A4 go/no-go） =="
$B "cd /root/board_kit && bash board_smoke.sh" 2>&1 | tee deploy/board_kit/smoke_result.log
echo "== 完成: 出框 JSON 含 boxes 即 A4 go；后续 TCP/UIO 见 PROGRESS =="
