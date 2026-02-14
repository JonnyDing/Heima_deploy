/*
 * Heima RL Deployment Program (Simulator or Real Robot build variant)
 *
 * - Simulator mode: gRPC MuJoCo client
 * - Real mode: DriverSDK client
 *
 * This version is metadata-driven:
 * - default_joint_pos / joint_stiffness / joint_damping / action_scale
 *   are read from ONNX custom metadata.
 * - observation order is aligned to the MuJoCo reference script:
 *   [command, base_ang_vel, projected_gravity, joint_pos_rel, joint_vel, last_action]
 */

#include "robot_interface.h"
#include "onnx_wrapper.h"
#include <chrono>
#include <csignal>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <unistd.h>
#include <vector>

volatile sig_atomic_t g_stop = 0;
void handleSignal(int) { g_stop = 1; }

static void rpyToRotationMatrix(float roll, float pitch, float yaw, float R[9]) {
    float cr = cosf(roll);
    float sr = sinf(roll);
    float cp = cosf(pitch);
    float sp = sinf(pitch);
    float cy = cosf(yaw);
    float sy = sinf(yaw);

    R[0] = cy * cp;
    R[1] = cy * sp * sr - sy * cr;
    R[2] = cy * sp * cr + sy * sr;
    R[3] = sy * cp;
    R[4] = sy * sp * sr + cy * cr;
    R[5] = sy * sp * cr - cy * sr;
    R[6] = -sp;
    R[7] = cp * sr;
    R[8] = cp * cr;
}

static void rotateInverse(const float R[9], const float v[3], float out[3]) {
    out[0] = R[0] * v[0] + R[3] * v[1] + R[6] * v[2];
    out[1] = R[1] * v[0] + R[4] * v[1] + R[7] * v[2];
    out[2] = R[2] * v[0] + R[5] * v[1] + R[8] * v[2];
}

static float pdControl(float targetPos, float actualPos, float actualVel, float kp, float kd) {
    return kp * (targetPos - actualPos) - kd * actualVel;
}

static bool loadMetadataVector(
    const OnnxWrapper& onnx,
    const std::string& key,
    size_t expected_size,
    std::vector<float>& out) {
    if (!onnx.getMetadataFloatArray(key, out)) {
        std::cerr << "Missing/invalid ONNX metadata key: " << key << std::endl;
        return false;
    }
    if (out.size() == expected_size) {
        return true;
    }
    if (key == "action_scale" && out.size() == 1 && expected_size > 1) {
        out.resize(expected_size, out[0]);
        return true;
    }
    std::cerr << "Metadata size mismatch for key " << key << ": expected "
              << expected_size << ", got " << out.size() << std::endl;
    return false;
}

static void buildObservation(
    const std::vector<float>& rpy,
    const std::vector<float>& base_ang_vel,
    const std::vector<float>& joint_pos,
    const std::vector<float>& joint_vel,
    const float commands[3],
    const std::vector<float>& default_joint_pos,
    const std::vector<float>& last_action,
    std::vector<float>& obs) {
    const int n = static_cast<int>(joint_pos.size());
    obs.resize(9 + 3 * n);
    int idx = 0;

    // 1) command (3)
    obs[idx++] = commands[0];
    obs[idx++] = commands[1];
    obs[idx++] = commands[2];

    // 2) base_ang_vel (3)
    obs[idx++] = base_ang_vel[0];
    obs[idx++] = base_ang_vel[1];
    obs[idx++] = base_ang_vel[2];

    // 3) projected gravity (3)
    float R[9];
    rpyToRotationMatrix(rpy[0], rpy[1], rpy[2], R);
    float gravity_world[3] = {0.0f, 0.0f, -1.0f};
    float projected_gravity[3];
    rotateInverse(R, gravity_world, projected_gravity);
    obs[idx++] = projected_gravity[0];
    obs[idx++] = projected_gravity[1];
    obs[idx++] = projected_gravity[2];

    // 4) joint_pos_rel (N)
    for (int i = 0; i < n; ++i) {
        obs[idx++] = joint_pos[i] - default_joint_pos[i];
    }
    // 5) joint_vel (N)
    for (int i = 0; i < n; ++i) {
        obs[idx++] = joint_vel[i];
    }
    // 6) last_action (N)
    for (int i = 0; i < n; ++i) {
        obs[idx++] = (i < static_cast<int>(last_action.size())) ? last_action[i] : 0.0f;
    }
}

int main(int argc, char** argv) {
    std::string mode = "sim";
    std::string onnx_file = "policy_heima_noarm.onnx";
    std::string config = "";
    float cmd_vx = 0.0f, cmd_vy = 0.0f, cmd_wz = 0.0f;

    if (argc > 1) mode = argv[1];
    if (argc > 2) onnx_file = argv[2];
    if (argc > 3) config = argv[3];
    if (argc > 4) cmd_vx = std::stof(argv[4]);
    if (argc > 5) cmd_vy = std::stof(argv[5]);
    if (argc > 6) cmd_wz = std::stof(argv[6]);

    if (config.empty()) {
        config = ((mode == "sim" || mode == "simulator") ? "localhost:50051" : "config.xml");
    }

    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);

    std::cout << "=== Heima RL Deployment ===" << std::endl;
    std::cout << "Mode: " << mode << std::endl;
    std::cout << "ONNX model: " << onnx_file << std::endl;
    std::cout << "Config: " << config << std::endl;
    std::cout << "Commands: vx=" << cmd_vx << ", vy=" << cmd_vy << ", wz=" << cmd_wz << std::endl;

    auto robot = createRobotInterface(mode, config);
    if (!robot || !robot->init()) {
        std::cerr << "Failed to initialize robot interface" << std::endl;
        return 1;
    }

    OnnxWrapper onnx;
    if (!onnx.init(onnx_file)) {
        std::cerr << "Failed to load ONNX model: " << onnx_file << std::endl;
        return 1;
    }

    const int num_actions = static_cast<int>(onnx.getOutputSize());
    if (num_actions <= 0) {
        std::cerr << "Invalid action size: " << num_actions << std::endl;
        return 1;
    }
    const int expected_obs = 9 + 3 * num_actions;
    if (static_cast<int>(onnx.getInputSize()) != expected_obs) {
        std::cerr << "Input size mismatch: model expects " << onnx.getInputSize()
                  << ", but observation from action size " << num_actions
                  << " is " << expected_obs << std::endl;
        return 1;
    }

    std::vector<float> default_joint_pos, kp, kd, action_scale;
    if (!loadMetadataVector(onnx, "default_joint_pos", num_actions, default_joint_pos) ||
        !loadMetadataVector(onnx, "joint_stiffness", num_actions, kp) ||
        !loadMetadataVector(onnx, "joint_damping", num_actions, kd) ||
        !loadMetadataVector(onnx, "action_scale", num_actions, action_scale)) {
        return 1;
    }

    std::cout << "Metadata loaded from ONNX: num_actions=" << num_actions
              << ", obs_dim=" << expected_obs << std::endl;

    float commands[3] = {cmd_vx, cmd_vy, cmd_wz};
    std::vector<float> rpy(3, 0.0f), base_ang_vel(3, 0.0f);
    std::vector<float> joint_pos(12, 0.0f), joint_vel(12, 0.0f);
    std::vector<float> obs, actions(num_actions, 0.0f), last_action(num_actions, 0.0f);
    std::vector<float> torques(num_actions, 0.0f), current_torques(num_actions, 0.0f);

    if (mode == "real" || mode == "robot") {
        std::cout << "Real mode initialization: move to default pose..." << std::endl;
        if (!robot->fetchObs(rpy, base_ang_vel, joint_pos, joint_vel)) {
            std::cerr << "Failed to fetch initial state" << std::endl;
            return 1;
        }
        std::vector<float> initial_pos = joint_pos;
        const int interpolation_ticks = 3000;
        for (int t = 0; t < interpolation_ticks && !g_stop; ++t) {
            if (!robot->fetchObs(rpy, base_ang_vel, joint_pos, joint_vel)) {
                std::cerr << "Failed to fetch state during init" << std::endl;
                return 1;
            }
            float alpha = static_cast<float>(t) / static_cast<float>(interpolation_ticks);
            for (int i = 0; i < num_actions; ++i) {
                float target = initial_pos[i] * (1.0f - alpha) + default_joint_pos[i] * alpha;
                torques[i] = pdControl(target, joint_pos[i], joint_vel[i], kp[i], kd[i]);
            }
            current_torques = torques;
            robot->writeTorque(torques);
            usleep(1000);
        }
    } else {
        std::cout << "Simulator mode: skip default-pose ramp." << std::endl;
    }

    std::ofstream csv_file("observations_log.csv");
    if (csv_file.is_open()) {
        csv_file << "timestamp_ms,roll,pitch,yaw,ang_vel_x,ang_vel_y,ang_vel_z,";
        for (int i = 0; i < num_actions; ++i) csv_file << "joint_pos_" << i << ",";
        for (int i = 0; i < num_actions; ++i) csv_file << "joint_vel_" << i << ",";
        csv_file << "cmd_vx,cmd_vy,cmd_wz,";
        for (int i = 0; i < num_actions; ++i) csv_file << "action_" << i << ",";
        for (int i = 0; i < num_actions; ++i) csv_file << "torque_" << i << ",";
        for (int i = 0; i < expected_obs; ++i) {
            csv_file << "obs_" << i;
            if (i < expected_obs - 1) csv_file << ",";
        }
        csv_file << "\n";
        csv_file << std::fixed << std::setprecision(6);
    }

    std::cout << "Control loop start: policy 50Hz, communication 1kHz, PD update 200Hz" << std::endl;
    auto loop_start = std::chrono::steady_clock::now();
    auto last_policy = loop_start;
    int loop_count = 0, policy_count = 0, pd_counter = 0;
    const int policy_period_us = 20000;
    const int pd_period_ms = 5;

    while (!g_stop) {
        auto cycle_start = std::chrono::steady_clock::now();
        if (!robot->fetchObs(rpy, base_ang_vel, joint_pos, joint_vel)) {
            std::cerr << "Failed to fetch observations" << std::endl;
            break;
        }

        auto now = std::chrono::steady_clock::now();
        auto us = std::chrono::duration_cast<std::chrono::microseconds>(now - last_policy).count();
        if (us >= policy_period_us) {
            buildObservation(rpy, base_ang_vel, joint_pos, joint_vel, commands, default_joint_pos, last_action, obs);
            if (!onnx.run(obs, actions)) {
                std::cerr << "Inference failed" << std::endl;
                break;
            }
            last_action = actions;
            last_policy = now;
            policy_count++;

            if (csv_file.is_open()) {
                auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - loop_start).count();
                csv_file << elapsed_ms << "," << rpy[0] << "," << rpy[1] << "," << rpy[2] << ","
                         << base_ang_vel[0] << "," << base_ang_vel[1] << "," << base_ang_vel[2] << ",";
                for (int i = 0; i < num_actions; ++i) csv_file << joint_pos[i] << ",";
                for (int i = 0; i < num_actions; ++i) csv_file << joint_vel[i] << ",";
                csv_file << commands[0] << "," << commands[1] << "," << commands[2] << ",";
                for (int i = 0; i < num_actions; ++i) csv_file << actions[i] << ",";
                for (int i = 0; i < num_actions; ++i) csv_file << current_torques[i] << ",";
                for (int i = 0; i < expected_obs; ++i) {
                    csv_file << obs[i];
                    if (i < expected_obs - 1) csv_file << ",";
                }
                csv_file << "\n";
            }
        }

        if (pd_counter == 0) {
            for (int i = 0; i < num_actions; ++i) {
                float target_pos = default_joint_pos[i] + actions[i] * action_scale[i];
                torques[i] = pdControl(target_pos, joint_pos[i], joint_vel[i], kp[i], kd[i]);
            }
            current_torques = torques;
            robot->writeTorque(torques);
        }
        pd_counter++;
        if (pd_counter >= pd_period_ms) pd_counter = 0;

        loop_count++;
        if (loop_count % 100 == 0) {
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - loop_start).count();
            float comm_hz = (elapsed > 0) ? (1000.0f * loop_count / elapsed) : 0.0f;
            float pol_hz = (elapsed > 0) ? (1000.0f * policy_count / elapsed) : 0.0f;
            std::cout << "Loop " << loop_count << " | Comm " << comm_hz
                      << " Hz | Policy " << pol_hz
                      << " Hz | rpy=(" << rpy[0] << "," << rpy[1] << "," << rpy[2] << ")" << std::endl;
        }

        auto cycle_end = std::chrono::steady_clock::now();
        auto cycle_us = std::chrono::duration_cast<std::chrono::microseconds>(cycle_end - cycle_start).count();
        int sleep_us = 1000 - static_cast<int>(cycle_us);
        if (sleep_us > 0) usleep(sleep_us);
    }

    std::cout << "Shutting down..." << std::endl;
    robot->shutdown();
    if (csv_file.is_open()) {
        csv_file.close();
        std::cout << "CSV saved: observations_log.csv (" << policy_count << " policy samples)" << std::endl;
    }
    std::cout << "Done." << std::endl;
    return 0;
}
