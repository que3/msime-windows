#pragma once

#include <winsock2.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

// 回环地址上的假对话服务，给传输层、AI 联想 worker 和「测试连接 / 查询模型」的用例用，测试因此
// 不碰外网。它按请求路径回不同形状的响应：
//   .../messages   Claude Messages API 的形状
//   .../models     模型列表
//   其它            OpenAI Chat Completions 的形状
// 回复文本默认是一段联想候选 JSON；hold_first 时第一个请求被扣住（回复 "old"），直到 ReleaseFirst。
class LocalChatServer
{
  public:
    explicit LocalChatServer(bool hold_first = false) : hold_first_(hold_first)
    {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
            throw std::runtime_error("WSAStartup failed");
        const auto fail = [this](const char *message) {
            if (listener_ != INVALID_SOCKET)
                closesocket(listener_);
            WSACleanup();
            throw std::runtime_error(message);
        };
        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener_ == INVALID_SOCKET)
            fail("socket failed");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (bind(listener_, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 || listen(listener_, 2) != 0)
            fail("bind or listen failed");
        int length = sizeof(address);
        if (getsockname(listener_, reinterpret_cast<sockaddr *>(&address), &length) != 0)
            fail("getsockname failed");
        base_ = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port));
        endpoint_ = base_ + "/v1/chat/completions";
        worker_ = std::thread([this] { Run(); });
    }

    ~LocalChatServer()
    {
        stop_ = true;
        ReleaseFirst();
        if (worker_.joinable())
            worker_.join();
        if (first_worker_.joinable())
            first_worker_.join();
        closesocket(listener_);
        WSACleanup();
    }

    // http://127.0.0.1:<port>/v1/chat/completions
    const std::string &Endpoint() const
    {
        return endpoint_;
    }

    // http://127.0.0.1:<port>
    const std::string &Base() const
    {
        return base_;
    }

    // 替换回复里的文本（choices[0].message.content / content[0].text）。
    void SetReplyText(std::string text)
    {
        std::lock_guard lock(mutex_);
        reply_text_ = std::move(text);
    }

    // 让 .../models 回这个状态码和响应体；默认 200 和一份两个模型的清单。
    void SetModelsReply(int status, std::string body)
    {
        std::lock_guard lock(mutex_);
        models_status_ = status;
        models_body_ = std::move(body);
    }

    bool WaitForRequests(int count, std::chrono::milliseconds timeout = std::chrono::seconds(5))
    {
        std::unique_lock lock(mutex_);
        return cv_.wait_for(lock, timeout, [&] { return accepted_ >= count; });
    }

    std::chrono::steady_clock::time_point SecondRequestAt()
    {
        std::lock_guard lock(mutex_);
        return second_accepted_at_;
    }

    // 收到的请求原文（请求行、请求头和请求体），按到达顺序。
    std::vector<std::string> Requests()
    {
        std::lock_guard lock(mutex_);
        return requests_;
    }

    void ReleaseFirst()
    {
        {
            std::lock_guard lock(mutex_);
            first_released_ = true;
        }
        cv_.notify_all();
    }

  private:
    static std::string JsonString(const std::string &text)
    {
        std::string escaped = "\"";
        for (const char ch : text)
        {
            if (ch == '"' || ch == '\\')
                escaped += '\\';
            if (ch == '\n')
            {
                escaped += "\\n";
                continue;
            }
            escaped += ch;
        }
        return escaped + "\"";
    }

    // 读完一个请求：请求头到空行为止，再按 Content-Length 读完请求体。
    static std::string ReadRequest(SOCKET client)
    {
        std::string request;
        char buffer[4096];
        size_t header_end = std::string::npos;
        while (header_end == std::string::npos)
        {
            const int received = recv(client, buffer, sizeof(buffer), 0);
            if (received <= 0)
                return request;
            request.append(buffer, static_cast<size_t>(received));
            header_end = request.find("\r\n\r\n");
        }
        size_t expected = 0;
        const size_t length_at = request.find("Content-Length:");
        if (length_at != std::string::npos && length_at < header_end)
            expected = static_cast<size_t>(std::atoi(request.c_str() + length_at + 15));
        while (request.size() < header_end + 4 + expected)
        {
            const int received = recv(client, buffer, sizeof(buffer), 0);
            if (received <= 0)
                break;
            request.append(buffer, static_cast<size_t>(received));
        }
        return request;
    }

    void Reply(SOCKET client, int number, const std::string &request)
    {
        if (hold_first_ && number == 1)
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [&] { return first_released_ || stop_; });
        }
        const size_t path_end = request.find(' ', 5);
        std::string path = request.substr(0, path_end == std::string::npos ? 0 : path_end);
        path = path.substr(0, path.find('?'));
        const auto ends_with = [&path](const std::string &suffix) {
            return path.size() >= suffix.size() &&
                   path.compare(path.size() - suffix.size(), suffix.size(), suffix) == 0;
        };
        int status = 200;
        std::string body;
        {
            std::lock_guard lock(mutex_);
            std::string text = reply_text_;
            if (text.empty())
            {
                text = std::string("{\"candidates\":[{\"text\":\"") + (number == 1 && hold_first_ ? "old" : "new") +
                       "\"}]}";
            }
            if (ends_with("/models"))
            {
                status = models_status_;
                body = models_body_;
            }
            else if (ends_with("/messages"))
            {
                body = "{\"type\":\"message\",\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":" +
                       JsonString(text) + "}],\"stop_reason\":\"end_turn\"}";
            }
            else
            {
                body = "{\"choices\":[{\"message\":{\"content\":" + JsonString(text) + "}}]}";
            }
        }
        const std::string response =
            "HTTP/1.1 " + std::to_string(status) + (status == 200 ? " OK" : " Error") +
            "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) +
            "\r\nConnection: close\r\n\r\n" + body;
        send(client, response.data(), static_cast<int>(response.size()), 0);
        closesocket(client);
    }

    void Run()
    {
        while (!stop_)
        {
            fd_set readers;
            FD_ZERO(&readers);
            FD_SET(listener_, &readers);
            timeval timeout{0, 100000};
            if (select(0, &readers, nullptr, nullptr, &timeout) <= 0)
                continue;
            SOCKET client = accept(listener_, nullptr, nullptr);
            if (client == INVALID_SOCKET)
                continue;
            const std::string request = ReadRequest(client);
            int number;
            {
                std::lock_guard lock(mutex_);
                number = ++accepted_;
                requests_.push_back(request);
                if (number == 2)
                    second_accepted_at_ = std::chrono::steady_clock::now();
            }
            cv_.notify_all();
            if (hold_first_ && number == 1)
                first_worker_ = std::thread([this, client, number, request] { Reply(client, number, request); });
            else
                Reply(client, number, request);
        }
    }

    SOCKET listener_ = INVALID_SOCKET;
    std::thread worker_;
    std::thread first_worker_;
    std::string base_;
    std::string endpoint_;
    bool hold_first_ = false;
    std::atomic<bool> stop_{false};
    std::mutex mutex_;
    std::condition_variable cv_;
    int accepted_ = 0;
    std::chrono::steady_clock::time_point second_accepted_at_{};
    bool first_released_ = false;
    std::string reply_text_;
    int models_status_ = 200;
    std::string models_body_ = "{\"data\":[{\"id\":\"model-b\"},{\"id\":\"model-a\"}]}";
    std::vector<std::string> requests_;
};
