#!/usr/bin/env python3
"""
Minimal MuJoCo gRPC server for heima_sim_deploy(sim mode).

RPCs (from mujoco_service.proto):
  - FetchObs: returns rpy/base_ang_vel/joint_pos/joint_vel
  - WriteTorque: receives 12-dim torque command

This server only simulates and exposes IO over gRPC.
Policy inference / command generation is done by heima_sim_deploy client.
"""

import argparse
import concurrent.futures
import os
import signal
import threading
import time

import grpc
import mujoco
import mujoco.viewer
import numpy as np

import mujoco_service_pb2 as pb2
import mujoco_service_pb2_grpc as pb2_grpc


def quat_to_rpy_wxyz(quat: np.ndarray) -> np.ndarray:
    """Convert quaternion (w, x, y, z) to roll/pitch/yaw."""
    w, x, y, z = quat

    sinr_cosp = 2.0 * (w * x + y * z)
    cosr_cosp = 1.0 - 2.0 * (x * x + y * y)
    roll = np.arctan2(sinr_cosp, cosr_cosp)

    sinp = 2.0 * (w * y - z * x)
    if abs(sinp) >= 1.0:
        pitch = np.sign(sinp) * (np.pi / 2.0)
    else:
        pitch = np.arcsin(sinp)

    siny_cosp = 2.0 * (w * z + x * y)
    cosy_cosp = 1.0 - 2.0 * (y * y + z * z)
    yaw = np.arctan2(siny_cosp, cosy_cosp)

    return np.array([roll, pitch, yaw], dtype=np.float32)


class SharedState:
    def __init__(self, num_actions: int):
        self.lock = threading.Lock()
        self.torques = np.zeros(num_actions, dtype=np.float32)
        self.rpy = np.zeros(3, dtype=np.float32)
        self.base_ang_vel = np.zeros(3, dtype=np.float32)
        self.joint_pos = np.zeros(num_actions, dtype=np.float32)
        self.joint_vel = np.zeros(num_actions, dtype=np.float32)


class MuJoCoService(pb2_grpc.MuJoCoServiceServicer):
    def __init__(self, shared: SharedState):
        self.shared = shared

    def FetchObs(self, request, context):
        with self.shared.lock:
            return pb2.FetchObsResponse(
                rpy=self.shared.rpy.tolist(),
                base_ang_vel=self.shared.base_ang_vel.tolist(),
                joint_pos=self.shared.joint_pos.tolist(),
                joint_vel=self.shared.joint_vel.tolist(),
            )

    def WriteTorque(self, request, context):
        torques = np.asarray(request.torques, dtype=np.float32)
        with self.shared.lock:
            n = min(len(torques), len(self.shared.torques))
            if n > 0:
                self.shared.torques[:n] = torques[:n]
            if n < len(self.shared.torques):
                self.shared.torques[n:] = 0.0
        return pb2.WriteTorqueResponse(success=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--xml_path", required=True, help="Path to MuJoCo XML model")
    parser.add_argument("--host", default="0.0.0.0", help="gRPC bind host")
    parser.add_argument("--port", type=int, default=50051, help="gRPC bind port")
    parser.add_argument("--sim_dt", type=float, default=0.005, help="MuJoCo timestep")
    parser.add_argument("--num_actions", type=int, default=12, help="Controlled joint count")
    parser.add_argument("--base_body", default="base_link", help="Base body name in MuJoCo model")
    args = parser.parse_args()

    if not os.path.exists(args.xml_path):
        raise FileNotFoundError(f"XML not found: {args.xml_path}")

    mj_model = mujoco.MjModel.from_xml_path(args.xml_path)
    mj_data = mujoco.MjData(mj_model)
    mj_model.opt.timestep = float(args.sim_dt)

    base_body_id = mujoco.mj_name2id(mj_model, mujoco.mjtObj.mjOBJ_BODY, args.base_body)
    if base_body_id == -1:
        raise ValueError(f"Body '{args.base_body}' not found in model")

    shared = SharedState(args.num_actions)
    stop_event = threading.Event()

    server = grpc.server(concurrent.futures.ThreadPoolExecutor(max_workers=4))
    pb2_grpc.add_MuJoCoServiceServicer_to_server(MuJoCoService(shared), server)
    bind_addr = f"{args.host}:{args.port}"
    server.add_insecure_port(bind_addr)
    server.start()
    print(f"[gRPC] Serving at {bind_addr}")
    print(f"[SIM ] XML: {args.xml_path}")

    def on_sigint(sig, frame):
        stop_event.set()

    signal.signal(signal.SIGINT, on_sigint)
    signal.signal(signal.SIGTERM, on_sigint)

    with mujoco.viewer.launch_passive(mj_model, mj_data) as viewer:
        while viewer.is_running() and not stop_event.is_set():
            step_start = time.time()

            with shared.lock:
                mj_data.ctrl[: args.num_actions] = shared.torques

            mujoco.mj_step(mj_model, mj_data)

            qpos = mj_data.qpos[7 : 7 + args.num_actions].astype(np.float32, copy=True)
            qvel = mj_data.qvel[6 : 6 + args.num_actions].astype(np.float32, copy=True)
            base_ang_vel = mj_data.qvel[3:6].astype(np.float32, copy=True)
            base_quat = mj_data.xquat[base_body_id].astype(np.float32, copy=True)
            rpy = quat_to_rpy_wxyz(base_quat)

            with shared.lock:
                shared.joint_pos[:] = qpos
                shared.joint_vel[:] = qvel
                shared.base_ang_vel[:] = base_ang_vel
                shared.rpy[:] = rpy

            viewer.sync()

            elapsed = time.time() - step_start
            sleep_time = args.sim_dt - elapsed
            if sleep_time > 0.0:
                time.sleep(sleep_time)

    print("[SIM ] Stopping...")
    server.stop(grace=1.0)


if __name__ == "__main__":
    main()

