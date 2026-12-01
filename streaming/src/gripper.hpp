#pragma once

#include <chrono>
#include <cmath>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <franka/gripper.h>
#include <nlohmann/json.hpp>

namespace streaming {
// Owned by the network thread. Only the blocking move/grasp runs off-thread;
// libfranka documents Gripper methods as threadsafe. Never used by the arm callback.
class GripperSession {
public:
    explicit GripperSession(const std::string& ip) : gripper_(ip) {
        read_state(); // Connect/read only: no homing, opening or grasping.
    }
    ~GripperSession() { cancel(); }

    void check() {
        if (work_.valid() && work_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            try {
                succeeded_ = work_.get();
                // A failed grasp is an observation, not permission to retry.
                if (!succeeded_ && issued_ == 1)
                    fault_ = "gripper open command failed";
            } catch (const std::exception& exc) { fault_ = exc.what(); }
        }
        if (!fault_.empty()) throw std::runtime_error("gripper: " + fault_);
    }

    void set_command(int command) {
        check();
        if (command < -1 || command > 1)
            throw std::invalid_argument("gripper command must be -1 close, 0 hold or +1 open");
        if (command != 0) desired_ = command;
        dispatch();
    }

    nlohmann::json snapshot() {
        check();
        dispatch();
        const auto state = read_state();
        return {{"width_m", state.width}, {"max_width_m", state.max_width},
                {"is_grasped", state.is_grasped}, {"robot_time", state.time.toSec()},
                {"command", desired_}, {"issued_command", issued_},
                {"busy", work_.valid()}, {"command_succeeded", succeeded_}};
    }

    void cancel() noexcept {
        desired_ = 0; // Discard pending reversals; never open on stop/disconnect.
        if (work_.valid()) {
            try {
                // Repeat until the worker has returned: a just-created async task
                // may not have entered move/grasp when the first stop is sent.
                while (work_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                    if (!gripper_.stop()) throw std::runtime_error("gripper stop failed");
                    work_.wait_for(std::chrono::milliseconds(20));
                }
                work_.get(); // False after explicit cancellation is expected.
            } catch (const std::exception& exc) {
                fault_ = exc.what();
                std::cerr << "gripper cancellation failed: " << fault_ << '\n';
                if (work_.valid()) {
                    try { work_.get(); }
                    catch (const std::exception& pending) {
                        std::cerr << "gripper worker failed: " << pending.what() << '\n';
                    }
                }
            }
        }
        issued_ = 0;
    }

private:
    franka::GripperState read_state() {
        const auto state = gripper_.readOnce();
        if (!std::isfinite(state.width) || !std::isfinite(state.max_width) ||
            state.width < 0 || state.max_width <= 0 || state.max_width > 0.09 ||
            state.width > state.max_width + 0.001)
            throw std::runtime_error("invalid Panda gripper width; check fingers and homing manually");
        max_width_ = state.max_width;
        return state;
    }

    void dispatch() {
        if (work_.valid() || desired_ == 0 || desired_ == issued_) return;
        const int command = desired_;
        const double width = max_width_;
        work_ = std::async(std::launch::async, [this, command, width] {
            // Fixed bring-up settings: 0.05 m/s, 20 N. Binary endpoint control,
            // not LIBERO's incremental simulated finger dynamics.
            return command == 1 ? gripper_.move(width, 0.05)
                                : gripper_.grasp(0.0, 0.05, 20.0, 0.005, width);
        });
        issued_ = command;
        succeeded_ = false;
    }

    franka::Gripper gripper_;
    std::future<bool> work_;
    double max_width_ = 0;
    int desired_ = 0, issued_ = 0;
    bool succeeded_ = false;
    std::string fault_;
};
} // namespace streaming
