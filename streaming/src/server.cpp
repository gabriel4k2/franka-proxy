// LeFranX-derived streaming backend. Modified from upstream architecture:
// explicit sessions, Asio framing, nonblocking callback handoff, lab settings.
// See ../UPSTREAM.md and ../LICENSE.LeFranX (Apache-2.0).
#include "control.hpp"
#include "network.hpp"
#include "gripper.hpp"

#include <atomic>
#include <csignal>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>
#include <franka/exception.h>
#include <franka/robot.h>

namespace {
volatile std::sig_atomic_t interrupted = 0;
void interrupt(int) { interrupted = 1; }

using namespace streaming;

std::string transport_failure_message(const std::string& detail) {
    return "FCI transport failed: " + detail +
           ". Check robot/FCI readiness and the robot network, then restart the streaming server. "
           "No automatic reconnection or error recovery was attempted.";
}

// Local wall time for correlating with client recordings. Never call from the callback.
void log_line(const std::string& message) {
    const auto now = std::chrono::system_clock::now();
    const auto seconds = std::chrono::system_clock::to_time_t(now);
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
        now.time_since_epoch()).count() % 1000;
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &seconds);
#else
    localtime_r(&seconds, &local);
#endif
    std::cerr << '[' << std::put_time(&local, "%H:%M:%S") << '.' << std::setfill('0')
              << std::setw(3) << millis << "] " << message << std::endl;
}

// Empty when at rest; otherwise names the first offending value for the operator.
// Reflex mode can keep stale desired values, so measured_only checks dq alone.
std::string rest_violation(const franka::RobotState& state, bool measured_only = false) {
    const auto check = [](const char* name, const Joints& values, double limit) -> std::string {
        for (std::size_t i = 0; i < values.size(); ++i)
            if (!std::isfinite(values[i]) || std::abs(values[i]) > limit) {
                std::ostringstream out;
                out << name << '[' << i + 1 << "]=" << values[i] << " (limit " << limit << ')';
                return out.str();
            }
        return {};
    };
    if (auto why = check("dq", state.dq, 0.01); !why.empty() || measured_only) return why;
    if (auto why = check("dq_d", state.dq_d, 0.001); !why.empty()) return why;
    return check("ddq_d", state.ddq_d, 0.01);
}

bool at_rest(const franka::RobotState& state) { return rest_violation(state).empty(); }

// Thrown at control entry. libfranka cancels the motion (no command was sent,
// no reflex) and rethrows it unchanged, so run() can tell it apart.
class NotAtRest : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class RobotSession {
public:
    RobotSession(const std::string& ip, bool realtime, bool with_gripper, int timing_retries)
        : robot_(ip, realtime ? franka::RealtimeConfig::kEnforce : franka::RealtimeConfig::kIgnore),
          retries_(timing_retries, std::chrono::seconds(10)) {
        state_ = robot_.readOnce();
        sampled_ = Clock::now();
        if (with_gripper) gripper_ = std::make_unique<GripperSession>(ip);
    }
    ~RobotSession() { stop(); }

    bool transport_failed() const { return transport_failed_; }

    void request_stop() {
        stop_requested_ = true;
        if (gripper_) gripper_->cancel();
    }

    Json handle(const Json& request) {
        if (transport_failed_) {
            std::lock_guard lock(mutex_);
            throw FatalSessionError(fault_);
        }
        const auto op = request.at("op").get<std::string>();
        if (op == "start") {
            if (request.value("require_gripper", false) && !gripper_)
                throw std::runtime_error("LIBERO requires server --with-gripper");
            if (gripper_) gripper_->check();
            start();
        }
        else if (op == "stop") stop();
        else if (op == "target") {
            // Without real-time guarantees the 1 kHz loop can stall (>100 ms, usually
            // just before a timing reflex), and a recovery clears ready_ for ~1-2 s.
            // Delay this step until state is fresh again rather than fail it; it is
            // then validated against that fresh state below.
            const auto deadline = Clock::now() + std::chrono::seconds(8);
            while (running_ && !stop_requested_ && !interrupted && Clock::now() < deadline) {
                if (ready_) {
                    std::lock_guard lock(mutex_);
                    if (Clock::now() - sampled_ <= std::chrono::milliseconds(100)) break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (!running_ || !ready_ || stop_requested_)
                throw std::runtime_error("no accepting stream; call start explicitly");
            const auto& values = request.at("q");
            if (!values.is_array() || values.size() != 7)
                throw std::invalid_argument("q must contain exactly seven numbers");
            Joints q;
            for (std::size_t i = 0; i < 7; ++i) {
                if (!values[i].is_number()) throw std::invalid_argument("q must contain numbers");
                q[i] = values[i].get<double>();
            }
            int gripper_command = 0;
            if (request.contains("gripper")) {
                if (!gripper_) throw std::runtime_error("server was not started --with-gripper");
                const auto& value = request.at("gripper");
                if (!value.is_number_integer() || value < -1 || value > 1)
                    throw std::invalid_argument("gripper must be -1 close, 0 hold or +1 open");
                gripper_command = value.get<int>();
            }
            // Validation and timestamping happen outside the real-time callback.
            std::lock_guard lock(mutex_);
            if (Clock::now() - sampled_ > std::chrono::milliseconds(100))
                throw std::runtime_error("robot state is stale");
            check_target(q, state_.q);
            if (gripper_) gripper_->check();
            if (request.contains("gripper")) gripper_->set_command(gripper_command);
            target_ = Target{q, Clock::now(), ++sequence_};
            return {{"sequence", sequence_}};
        } else if (op != "state") {
            throw std::invalid_argument("unknown operation");
        }
        return snapshot();
    }

    void stop() {
        request_stop();
        if (worker_.joinable()) worker_.join();
    }

private:
    void start() {
        if (running_) throw std::runtime_error("stream already running or stopping");
        if (worker_.joinable()) worker_.join();
        const auto state = robot_.readOnce();
        check_target(state.q, state.q);
        if (const auto why = rest_violation(state); !why.empty())
            throw std::runtime_error("start requires the robot to be at rest: " + why);

        configure();
        retries_.reset();
        {
            std::lock_guard lock(mutex_);
            state_ = state;
            sampled_ = Clock::now();
            target_ = {};
            applied_sequence_ = 0;
            status_ = "holding";
            reason_ = "";
            fault_.clear();
            recoveries_ = 0;
            last_recovery_.clear();
        }
        ready_ = false;
        stop_requested_ = false;
        running_ = true;
        try { worker_ = std::thread([this] { run(); }); }
        catch (...) { running_ = false; throw; }

        const auto deadline = Clock::now() + std::chrono::seconds(3);
        while (!ready_ && running_ && !interrupted && Clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (ready_ && running_ && !interrupted) return;
        stop();
        std::lock_guard lock(mutex_);
        if (transport_failed_) throw FatalSessionError(fault_);
        throw std::runtime_error(fault_.empty() ? "stream startup interrupted or timed out" : fault_);
    }

    // Existing proxy's normal-motion settings, NOT LeFranX's 250 Nm limits.
    // Unlike the existing helper, failures propagate and prevent control.
    void configure() {
        robot_.setJointImpedance({{3000, 3000, 3000, 2500, 2500, 2000, 2000}});
        robot_.setCollisionBehavior(
            {{20, 20, 18, 18, 16, 14, 12}}, {{40, 40, 38, 38, 36, 34, 32}},
            {{20, 20, 18, 18, 16, 14, 12}}, {{40, 40, 38, 38, 36, 34, 32}},
            {{20, 20, 20, 25, 25, 25}}, {{40, 40, 40, 45, 45, 45}},
            {{20, 20, 20, 25, 25, 25}}, {{40, 40, 40, 45, 45, 45}});
    }

    void run() {
        try {
            bool recovered = false;
            int settle_attempts = 0;
            for (;;) {
                try {
                    control_session();
                    break;
                } catch (const franka::ControlException& exc) {
                    if (!recover_from_timing_reflex(exc)) throw;
                    recovered = true;
                    settle_attempts = 0;
                } catch (const NotAtRest& exc) {
                    // Only right after a recovery: the arm may still settle as control
                    // re-engages. A plain start stays strict. No command was sent.
                    if (!recovered || stop_requested_ || ++settle_attempts > 3) throw;
                    log_line(std::string(exc.what()) + "; waiting for rest, re-entry " +
                             std::to_string(settle_attempts) + "/3");
                    resume_hold(settle("re-entry", false));
                }
                if (stop_requested_) break; // recovered to idle; a stop needs no new session
            }
        } catch (const franka::NetworkException& exc) {
            std::lock_guard lock(mutex_);
            fault_ = transport_failure_message(exc.what());
            transport_failed_ = true;
            std::cerr << "stream failed: " << fault_ << '\n';
        } catch (const std::exception& exc) {
            // Throwing out of the callback aborts control through libfranka.
            // Never pretend a discontinuous zero command was a smooth stop.
            std::lock_guard lock(mutex_);
            fault_ = exc.what();
            std::cerr << "stream failed: " << fault_ << '\n';
        }
        {
            std::lock_guard lock(mutex_);
            status_ = fault_.empty() ? "inactive" : "failed";
        }
        running_ = false;
    }

    // Returns false for anything but a pure timing reflex, which the caller then
    // rethrows. Throws when the budget is spent or recovery itself fails.
    bool recover_from_timing_reflex(const franka::ControlException& exc) {
        if (stop_requested_ || retries_.limit() <= 0) return false;
        ready_ = false; // targets wait instead of entering a session under recovery
        const auto reflex = robot_.readOnce();
        const auto last = static_cast<std::string>(reflex.last_motion_errors);
        const auto current = static_cast<std::string>(reflex.current_errors);
        if (!is_timing_reflex(reflex.robot_mode == franka::RobotMode::kReflex, last, current)) {
            log_line("not retrying reflex: robot_mode=" +
                     std::to_string(static_cast<int>(reflex.robot_mode)) +
                     " last_motion_errors=" + last + " current_errors=" + current);
            return false;
        }
        if (!retries_.consume(Clock::now()))
            throw std::runtime_error(std::string(exc.what()) +
                "\nTiming-reflex retry budget exhausted (" + std::to_string(retries_.limit()) +
                " within 10 s); not retrying. Check PC scheduling/load and the robot network.");
        std::uint64_t count;
        {
            std::lock_guard lock(mutex_);
            count = ++recoveries_;
            last_recovery_ = exc.what();
            status_ = "recovering";
        }
        log_line("timing reflex #" + std::to_string(count) + ", retrying: " + exc.what());
        settle("reflex stop", true); // like the lab client's pause before recovery
        robot_.automaticErrorRecovery();
        const auto state = settle("recovery", false);
        configure();
        resume_hold(state);
        log_line("timing reflex #" + std::to_string(count) +
                 " recovered; holding at measured pose until the next target");
        return true;
    }

    // Returns once the arm stayed at rest for 300 consecutive ms; throws after 3 s.
    // A single quiet sample is not enough: the arm can sag as brakes/control release.
    franka::RobotState settle(const char* phase, bool measured_only) {
        const auto deadline = Clock::now() + std::chrono::seconds(3);
        auto quiet_since = Clock::now();
        for (;;) {
            const auto state = robot_.readOnce();
            const auto now = Clock::now();
            const auto why = rest_violation(state, measured_only);
            if (!why.empty()) quiet_since = now;
            else if (now - quiet_since >= std::chrono::milliseconds(300)) return state;
            if (now > deadline)
                throw std::runtime_error(std::string("robot not at rest after ") + phase +
                                         " within 3 s: " +
                                         (why.empty() ? "intermittent motion" : why));
        }
    }

    // Worker thread, between sessions: next session holds at this measured pose.
    void resume_hold(const franka::RobotState& state) {
        check_target(state.q, state.q);
        std::lock_guard lock(mutex_);
        state_ = state;
        sampled_ = Clock::now();
        target_ = {}; // never resume toward a pre-reflex target
        status_ = "holding";
        reason_ = "";
    }

    void control_session() {
        Control control;
        Target current;
        bool first = true;
        robot_.control([&](const franka::RobotState& state, franka::Duration) {
            const auto now = Clock::now();
            if (first) {
                // Recheck at actual control entry, not just at the earlier readOnce.
                check_target(state.q, state.q);
                if (const auto why = rest_violation(state); !why.empty())
                    throw NotAtRest("robot moved before control entry: " + why);
                first = false;
            }
            {
                std::unique_lock lock(mutex_, std::try_to_lock);
                if (lock.owns_lock()) current = target_;
            }
            const auto velocity = control.step(state.q, state.dq, state.dq_d,
                                               current, now, stop_requested_);
            {
                std::unique_lock lock(mutex_, std::try_to_lock);
                if (lock.owns_lock()) {
                    state_ = state;
                    sampled_ = now;
                    status_ = control.status;
                    reason_ = control.reason;
                    applied_sequence_ = current.sequence;
                    ready_ = true;
                }
            }
            const franka::JointVelocities command(velocity);
            return control.finished ? franka::MotionFinished(command) : command;
        }, franka::ControllerMode::kJointImpedance, true, 100.);
    }

    Json snapshot() {
        if (!running_) {
            if (worker_.joinable()) worker_.join();
            // No background state reader competing for ownership of robot_.
            const auto state = robot_.readOnce();
            std::lock_guard lock(mutex_);
            state_ = state;
            sampled_ = Clock::now();
        }
        franka::RobotState state;
        std::string status, message;
        std::uint64_t sequence, recoveries;
        std::string last_recovery;
        Clock::time_point sampled;
        {
            std::lock_guard lock(mutex_);
            state = state_;
            status = status_;
            message = fault_.empty() ? reason_ : fault_;
            sequence = applied_sequence_;
            sampled = sampled_;
            recoveries = recoveries_;
            last_recovery = last_recovery_;
        }
        if (status == "failed" && gripper_) gripper_->cancel();
        Json result = {{"q", state.q}, {"dq", state.dq}, {"status", status}, {"message", message},
                       {"sequence", sequence}, {"robot_time", state.time.toSec()},
                       {"state_age", std::chrono::duration<double>(Clock::now() - sampled).count()},
                       {"control_command_success_rate", state.control_command_success_rate},
                       {"recoveries", recoveries}, {"last_recovery", last_recovery}};
        result["gripper"] = gripper_ ? gripper_->snapshot() : Json(nullptr);
        return result;
    }

    franka::Robot robot_;
    std::unique_ptr<GripperSession> gripper_;
    std::thread worker_;
    std::atomic_bool running_{false}, ready_{false}, stop_requested_{false};
    std::atomic_bool transport_failed_{false};
    std::mutex mutex_;
    franka::RobotState state_{};
    Clock::time_point sampled_{};
    Target target_;
    std::uint64_t sequence_ = 0, applied_sequence_ = 0;
    const char* status_ = "inactive";
    const char* reason_ = "";
    std::string fault_;
    std::uint64_t recoveries_ = 0; // guarded by mutex_, like last_recovery_
    std::string last_recovery_;
    RetryBudget retries_; // worker thread only, or start() while no worker runs
};
} // namespace

int main(int argc, char** argv) {
    if (argc < 2 || std::string(argv[1]) == "--help") {
        std::cout << "Usage: franka_stream_server ROBOT_IP [BIND_ADDRESS] [PORT] [--allow-non-realtime] [--with-gripper] [--timing-retries N]\n"
                     "Defaults: 127.0.0.1:5000, realtime enforced, gripper disabled, 3 timing retries.\n"
                     "--with-gripper: measured width and async binary control (0.05 m/s, 20 N).\n"
                     "--timing-retries N: recover from at most N communication_constraints_violation\n"
                     "  reflexes within any 10 s, each resuming a hold at the measured pose;\n"
                     "  beyond that, or with N=0, the stream fails closed.\n"
                     "  Every other reflex always fails closed. Each retry is logged here and in state.\n"
                     "Stop the existing proxy first. No motion until a client sends start and target.\n";
        return argc < 2 ? 1 : 0;
    }
    try {
        bool realtime = true, with_gripper = false;
        int timing_retries = 3;
        std::vector<std::string> positional;
        for (int i = 2; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--allow-non-realtime") realtime = false;
            else if (arg == "--with-gripper") with_gripper = true;
            else if (arg == "--timing-retries") {
                if (++i >= argc) throw std::invalid_argument("--timing-retries needs a count");
                const std::string text = argv[i];
                std::size_t used = 0;
                timing_retries = std::stoi(text, &used);
                if (used != text.size() || timing_retries < 0 || timing_retries > 100)
                    throw std::invalid_argument("--timing-retries must be in [0, 100]");
            }
            else if (arg.rfind("--", 0) == 0) throw std::invalid_argument("unknown option: " + arg);
            else positional.push_back(arg);
        }
        if (positional.size() > 2) throw std::invalid_argument("invalid arguments; use --help");
        const auto address = asio::ip::make_address(positional.empty() ? "127.0.0.1" : positional[0]);
        const auto port_text = positional.size() < 2 ? std::string("5000") : positional[1];
        std::size_t used = 0;
        const auto port = std::stoul(port_text, &used);
        if (used != port_text.size() || port == 0 || port > 65535)
            throw std::invalid_argument("port must be in [1, 65535]");
        std::signal(SIGINT, interrupt);
        std::signal(SIGTERM, interrupt);
        asio::io_context io;
        RobotSession robot(argv[1], realtime, with_gripper, timing_retries);
        if (timing_retries > 0)
            std::cout << "Timing-reflex retries: up to " << timing_retries << " per 10 s\n";
        Network network(io, {address, static_cast<unsigned short>(port)},
                        [&](const Json& request) {
                            try { return robot.handle(request); }
                            catch (const franka::NetworkException& exc) {
                                robot.request_stop();
                                const auto message = transport_failure_message(exc.what());
                                std::cerr << message << '\n';
                                throw FatalSessionError(message);
                            }
                            catch (...) { robot.request_stop(); throw; }
                        },
                        [&] { robot.request_stop(); });
        std::cout << "Streaming server on " << address << ':' << port << '\n';
        while (!interrupted && !network.failed() &&
               (!robot.transport_failed() || network.fatal_reply_pending())) {
            io.run_for(std::chrono::milliseconds(20));
            io.restart();
        }
        network.shutdown(); // cancels socket reads before waiting for braking
        robot.stop();
        return network.failed() || robot.transport_failed() ? 1 : 0;
    } catch (const std::exception& exc) {
        std::cerr << exc.what() << '\n';
        return 1;
    }
}
