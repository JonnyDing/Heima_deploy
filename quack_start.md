# Remote Real-Mode Quick Start (rsync + ssh + build + run)

## 0. 本地变量（先改成你的真实信息）

```bash
REMOTE_USER=robot
REMOTE_HOST=192.168.1.50
REMOTE_PORT=22
REMOTE_DIR=/home/robot/HeimaFrameWork
```

## 1. 同步代码到远端（仅保留需要目录）

```bash
rsync -avzP --delete \
  -e "ssh -p ${REMOTE_PORT}" \
  /home/djw/Desktop/HeimaFrameWork/heima_simulator \
  /home/djw/Desktop/HeimaFrameWork/heimaSDK_copy \
  /home/djw/Desktop/HeimaFrameWork/loong_ctrl_locomotion-main \
  ${REMOTE_USER}@${REMOTE_HOST}:${REMOTE_DIR}/
```

## 2. 远端编译 real

```bash
ssh -p ${REMOTE_PORT} ${REMOTE_USER}@${REMOTE_HOST} << 'EOF'
set -e
cd /home/robot/HeimaFrameWork/heima_simulator/code
mkdir -p build_real
cd build_real
cmake -DBUILD_REAL_ROBOT=ON ..
cmake --build . --parallel
EOF
```

## 3. 远端运行 real（零速，记录日志）

```bash
ssh -t -p ${REMOTE_PORT} ${REMOTE_USER}@${REMOTE_HOST} << 'EOF'
set -e
cd /home/robot/HeimaFrameWork/heima_simulator/code/build_real
mkdir -p logs
LOG=logs/run_real_$(date +%F_%H%M%S).log
stdbuf -oL -eL ./heima_sim_deploy real \
  /home/robot/HeimaFrameWork/heima_simulator/code/checkpoints/policy_1.onnx \
  /home/robot/HeimaFrameWork/heimaSDK_copy/config.xml \
  0.0 0.0 0.0 2>&1 | tee "$LOG"
EOF
```

## 4. 拉回日志与 CSV 到本地

```bash
mkdir -p /home/djw/Desktop/HeimaFrameWork/_remote_logs

rsync -avzP -e "ssh -p ${REMOTE_PORT}" \
  ${REMOTE_USER}@${REMOTE_HOST}:${REMOTE_DIR}/heima_simulator/code/build_real/logs/ \
  /home/djw/Desktop/HeimaFrameWork/_remote_logs/

rsync -avzP -e "ssh -p ${REMOTE_PORT}" \
  ${REMOTE_USER}@${REMOTE_HOST}:${REMOTE_DIR}/heima_simulator/code/build_real/observations_log.csv \
  /home/djw/Desktop/HeimaFrameWork/_remote_logs/ 2>/dev/null || true
```

## 5. 可选：使用 tmux 保持会话

```bash
ssh -t -p ${REMOTE_PORT} ${REMOTE_USER}@${REMOTE_HOST} \
"cd ${REMOTE_DIR}/heima_simulator/code/build_real && tmux new -s heima_real"
```

## 常见问题

- `ecrt.h` 找不到：远端缺 EtherCAT 开发环境，需要先安装并确认头库路径。
- 运行即退出：先检查 `policy_1.onnx` 路径和 `config.xml` 路径。
- 权限问题：确认远端用户有访问设备与网卡权限（必要时使用现场规范账号）。
