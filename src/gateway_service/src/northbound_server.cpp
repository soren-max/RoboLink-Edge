#include "northbound_server.hpp"
#include <hv/HttpService.h>
#include <hv/WebSocketServer.h>
#include <hv/EventLoop.h>
#include <chrono>
#include <cmath>
#include <climits>
#include <stdexcept>

namespace gateway_service {
using hv::Json;

// 数字转换前先检查类型和范围，避免负数转无符号后得到超长租约。
static int64_t integer(const Json& j, int64_t lo, int64_t hi) {
    if (!j.is_number_integer() || j < lo || j > hi ||
        (j.is_number_unsigned() && j.get<uint64_t>() > static_cast<uint64_t>(hi)))
        throw std::invalid_argument("整数越界");
    return j.get<int64_t>();
}

static float speed(const Json& j) {
    if (!j.is_number() || !std::isfinite(j.get<float>()))
        throw std::invalid_argument("速度无效");
    return j.get<float>();
}

// HTTP 和 WS 共用校验和投递路径，避免两个入口执行不同的权限规则。
static ControlCommand parse_command(const std::string& op, const Json& j) {
    ControlCommand cmd;
    cmd.client_id = j.at("client_id").get<std::string>();
    if (cmd.client_id.empty() || cmd.client_id.size() > 128)
        throw std::invalid_argument("客户端标识无效");
    if (op == "lease/acquire" || op == "lease/renew") {
        cmd.op = op == "lease/acquire" ? Operation::Acquire : Operation::Renew;
        cmd.ttl_ms = integer(j.at("ttl_ms"), 1, UINT32_MAX);
        if (cmd.op == Operation::Acquire)
            cmd.priority = integer(j.at("priority"), INT_MIN, INT_MAX);
    } else if (op == "lease/release") {
        cmd.op = Operation::Release;
    } else if (op == "cmd_vel") {
        cmd.op = Operation::Velocity;
        cmd.linear = speed(j.at("linear"));
        cmd.angular = speed(j.at("angular"));
    } else if (op == "estop") {
        cmd.op = Operation::Estop;
        if (j.contains("reason")) cmd.reason = integer(j.at("reason"), 0, 255);
    } else if (op == "estop/clear") {
        cmd.op = Operation::Clear;
    } else {
        throw std::invalid_argument("未知命令");
    }
    return cmd;
}

struct NorthboundServer::Impl {
    CommandQueue<ControlCommand>& queue;
    hal_linux::EventFd& event;
    const GatewayStatusSnapshot& snapshot;
    hv::HttpService http;
    hv::WebSocketService ws;
    hv::WebSocketServer server; // 按成员声明逆序析构，保证回调停止后再释放服务对象

    Json status() const {
        const auto data = snapshot.read();
        const auto& s = data.sample;
        return {{"timestamp_ms", s.timestamp_ms}, {"wall_time_ns", s.wall_time_ns},
                {"mcu_seq", s.mcu_seq}, {"rx_total", s.rx_total},
                {"linear_vel", s.linear_vel}, {"angular_vel", s.angular_vel},
                {"cmd_linear_vel", s.cmd_linear_vel}, {"cmd_angular_vel", s.cmd_angular_vel},
                {"crc_error_count", s.crc_error_count}, {"shm_drop_count", s.shm_drop_count},
                {"link_state", s.link_state}, {"watchdog_state", data.watchdog_state},
                {"estop_latched", bool(s.estop_latched)}, {"mcu_state", s.mcu_state},
                {"lease_owner", data.owner}, {"priority", data.priority},
                {"lease_expires_ms", data.expires_ms}, {"command_drop_count", queue.drop_count()},
                {"ack_count", data.ack_count}, {"ack_type", data.ack_type},
                {"ack_seq", data.ack_seq}, {"ack_status", data.ack_status}};
    }

    int dispatch(std::string op, const std::string& body) {
        try {
            const auto j = Json::parse(body);
            if (op.empty()) {
                op = j.at("op").get<std::string>();
                if (op != "estop" && op != "cmd_vel") return 400;
            }
            auto cmd = parse_command(op, j);
            auto reply = cmd.reply;
            auto result = reply->result.get_future();
            const bool emergency = cmd.op == Operation::Estop;
            if (!queue.push_and_notify(std::move(cmd), event)) return 503;
            // 只有后台网络线程等待。停机时限制等待时间，急停即使请求超时仍保留。
            if (result.wait_for(std::chrono::milliseconds(500)) != std::future_status::ready) {
                if (!emergency) reply->claimed.exchange(true);
                return 504;
            }
            return result.get();
        } catch (const Json::exception&) {
            return 400;
        } catch (const std::invalid_argument&) {
            return 400;
        } catch (const std::exception&) {
            return 503;
        }
    }

    Impl(int port, CommandQueue<ControlCommand>& q, hal_linux::EventFd& e,
         const GatewayStatusSnapshot& s) : queue(q), event(e), snapshot(s) {
        http.staticDirs.clear(); // 控制端口只暴露显式路由
        http.enable_access_log = 0;
        http.GET("/api/v1/status", [this](HttpRequest*, HttpResponse* resp) {
            return resp->Json(status());
        });
        for (std::string op : {"lease/acquire", "lease/renew", "lease/release",
                               "cmd_vel", "estop", "estop/clear"}) {
            http.POST(("/api/v1/" + op).c_str(), [this, op](HttpRequest* req, HttpResponse* resp) {
                const int code = dispatch(op, req->body);
                resp->Json(Json{{"ok", code == 200}, {"status", code}});
                return code;
            });
        }

        // 在连接所属的网络循环里推送，慢客户端跳过旧快照，不把网络背压传给串口。
        ws.onopen = [this](const WebSocketChannelPtr& ch, const HttpRequestPtr& req) {
            if (req->Path() != "/ws/telemetry") {
                ch->close();
                return;
            }
            auto timer = ch->newContextPtr<hv::TimerID>();
            *timer = hv::setInterval(20, [this, ch](hv::TimerID) {
                if (ch->isConnected() && ch->isWriteComplete()) ch->send(status().dump());
            });
        };
        ws.onclose = [](const WebSocketChannelPtr& ch) {
            if (auto timer = ch->getContextPtr<hv::TimerID>()) hv::killTimer(*timer);
        };
        ws.onmessage = [this](const WebSocketChannelPtr& ch, const std::string& msg) {
            if (!ch->getContextPtr<hv::TimerID>()) return;
            const int code = dispatch("", msg);
            ch->send(Json{{"ok", code == 200}, {"status", code}}.dump());
        };
        server.registerHttpService(&http);
        server.registerWebSocketService(&ws);
        server.setHost("127.0.0.1"); // 无认证的控制面默认只接受本机连接
        server.setPort(port);
        server.setThreadNum(2);
        if (server.start() != 0) throw std::runtime_error("启动北向服务失败");
    }
};

NorthboundServer::NorthboundServer(int port, CommandQueue<ControlCommand>& q,
                                   hal_linux::EventFd& e, const GatewayStatusSnapshot& s)
    : impl_(std::make_unique<Impl>(port, q, e, s)) {}
NorthboundServer::~NorthboundServer() = default;
}  // namespace gateway_service
