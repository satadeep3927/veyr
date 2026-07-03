/*
 * main.cpp — Multi-threaded async TCP server (RESP protocol).
 *
 * Architecture mirrors Tokio: one io_context shared across N
 * OS threads (where N = hardware_concurrency). Each thread
 * calls io_context.run(), and Boost.Asio distributes socket
 * events across all of them.
 *
 * Supported commands:
 *   SET <key> <value>    — Lock-free insert/update.
 *   GET <key>            — Lock-free lookup.
 *   BGSAVE               — Trigger background COW snapshot.
 *   PING                 — Health check.
 */

#include "arena.h"
#include "veh_cow.h"
#include "bgsave.h"

#include <boost/asio.hpp>

#include <array>
#include <cctype>
#include <deque>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using boost::asio::ip::tcp;

/* ═══════════════════════════════════════════════════════════
 *  Session — one per TCP connection
 * ═══════════════════════════════════════════════════════════ */

class Session : public std::enable_shared_from_this<Session> {
public:
    Session(tcp::socket sock, boost::asio::io_context& io)
        : socket_(std::move(sock))
        , strand_(boost::asio::make_strand(io)) {}

    void start() { do_read(); }

private:
    /* ── Read loop ──────────────────────────────────────── */

    void do_read() {
        auto self = shared_from_this();
        socket_.async_read_some(
            boost::asio::buffer(read_buf_),
            boost::asio::bind_executor(strand_,
                [this, self](boost::system::error_code ec, size_t n) {
                    if (ec) return;
                    data_.append(read_buf_.data(), n);
                    process_buffer();
                    do_read();
                }));
    }

    /* ── RESP parser ────────────────────────────────────── */

    /*
     * Parses pipelined RESP arrays out of `data_`.
     * Partial commands are left in the buffer for the next read.
     */
    void process_buffer() {
        std::string response;

        while (!data_.empty()) {
            /* Skip non-RESP junk (e.g. bare newlines). */
            if (data_[0] != '*') {
                size_t nl = data_.find('\n');
                if (nl == std::string::npos) break;
                data_.erase(0, nl + 1);
                continue;
            }

            /* Parse *<num>\r\n */
            size_t crlf = data_.find("\r\n", 0);
            if (crlf == std::string::npos) break;

            int argc = 0;
            try { argc = std::stoi(data_.substr(1, crlf - 1)); }
            catch (...) { data_.erase(0, crlf + 2); continue; }

            size_t pos = crlf + 2;
            std::vector<std::string> args;
            bool complete = true;

            for (int i = 0; i < argc; ++i) {
                if (pos >= data_.size() || data_[pos] != '$')
                    { complete = false; break; }

                size_t lcrlf = data_.find("\r\n", pos);
                if (lcrlf == std::string::npos)
                    { complete = false; break; }

                int len = 0;
                try { len = std::stoi(data_.substr(pos + 1, lcrlf - pos - 1)); }
                catch (...) { complete = false; break; }

                pos = lcrlf + 2;
                if (pos + len + 2 > data_.size())
                    { complete = false; break; }

                args.emplace_back(data_, pos, static_cast<size_t>(len));
                pos += len + 2;
            }

            if (!complete) break;     /* need more bytes */
            data_.erase(0, pos);

            if (args.empty()) continue;

            dispatch(args, response);
        }

        if (!response.empty())
            enqueue_write(std::move(response));
    }

    /* ── Command dispatch ───────────────────────────────── */

    void dispatch(const std::vector<std::string>& args,
                  std::string& out) {
        /* Uppercase the command name. */
        std::string cmd = args[0];
        for (char& c : cmd)
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));

        if (cmd == "SET" && args.size() >= 3) {
            const auto& k = args[1];
            const auto& v = args[2];
            map_set(k.data(), static_cast<uint32_t>(k.size()),
                    v.data(), static_cast<uint32_t>(v.size()));
            out += "+OK\r\n";

        } else if (cmd == "GET" && args.size() >= 2) {
            const auto& k = args[1];
            const char* val     = nullptr;
            uint32_t    val_len = 0;

            if (map_get(k.data(), static_cast<uint32_t>(k.size()),
                        &val, &val_len)) {
                out += '$';
                out += std::to_string(val_len);
                out += "\r\n";
                out.append(val, val_len);
                out += "\r\n";
            } else {
                out += "$-1\r\n";
            }

        } else if (cmd == "BGSAVE") {
            std::thread(bgsave_run).detach();
            out += "+Background saving started\r\n";

        } else if (cmd == "PING") {
            out += "+PONG\r\n";

        } else {
            out += "-ERR unknown command '";
            out += cmd;
            out += "'\r\n";
        }
    }

    /* ── Write queue ────────────────────────────────────── */

    void enqueue_write(std::string buf) {
        bool idle = write_queue_.empty();
        write_queue_.push_back(std::move(buf));
        if (idle)
            flush_next();
    }

    void flush_next() {
        auto self = shared_from_this();
        boost::asio::async_write(
            socket_, boost::asio::buffer(write_queue_.front()),
            boost::asio::bind_executor(strand_,
                [this, self](boost::system::error_code ec, size_t) {
                    if (ec) return;
                    write_queue_.pop_front();
                    if (!write_queue_.empty())
                        flush_next();
                }));
    }

    /* ── Members ────────────────────────────────────────── */

    tcp::socket socket_;
    boost::asio::strand<boost::asio::io_context::executor_type> strand_;
    std::string              data_;
    std::deque<std::string>  write_queue_;
    std::array<char, READ_BUFFER_SIZE> read_buf_;
};

/* ═══════════════════════════════════════════════════════════
 *  Server — accepts connections
 * ═══════════════════════════════════════════════════════════ */

class Server {
public:
    Server(boost::asio::io_context& io, uint16_t port)
        : io_(io)
        , acceptor_(io, tcp::endpoint(tcp::v4(), port)) {
        accept_next();
    }

private:
    void accept_next() {
        acceptor_.async_accept(
            [this](boost::system::error_code ec, tcp::socket sock) {
                if (!ec)
                    std::make_shared<Session>(std::move(sock), io_)->start();
                accept_next();
            });
    }

    boost::asio::io_context& io_;
    tcp::acceptor            acceptor_;
};

/* ═══════════════════════════════════════════════════════════
 *  main
 * ═══════════════════════════════════════════════════════════ */

int main() {
    try {
        /* ── Initialize the database engine ─────────────── */
        std::cout << "[veyr] allocating " << (ARENA_SIZE >> 20)
                  << " MB arena...\n";

        g_arena = new Arena(ARENA_SIZE);
        map_init();
        veh_init();

        /* ── Start the network server ───────────────────── */
        boost::asio::io_context io;
        Server server(io, LISTEN_PORT);

        unsigned int nthreads = std::thread::hardware_concurrency();
        if (nthreads == 0) nthreads = 4;

        std::cout << "[veyr] listening on port " << LISTEN_PORT
                  << " with " << nthreads << " threads.\n";

        std::vector<std::thread> pool;
        pool.reserve(nthreads);
        for (unsigned int i = 0; i < nthreads; ++i)
            pool.emplace_back([&io]() { io.run(); });

        for (auto& t : pool)
            t.join();

        /* ── Cleanup ────────────────────────────────────── */
        veh_shutdown();
        delete g_arena;

    } catch (const std::exception& e) {
        std::cerr << "[veyr] fatal: " << e.what() << "\n";
        return 1;
    }

    return 0;
}
