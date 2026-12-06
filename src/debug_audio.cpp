// SPDX-License-Identifier: GPL-3.0-or-later
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#endif
#include "debug_audio.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <iomanip>
#include <mutex>
#include <random>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>

namespace selenis {
namespace {
#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket invalid_socket = INVALID_SOCKET;
void close_socket(Socket s) { closesocket(s); }
bool again() { return WSAGetLastError() == WSAEWOULDBLOCK; }
void nonblocking(Socket s) { u_long one = 1; if (ioctlsocket(s, FIONBIO, &one)) throw std::runtime_error("audio socket nonblocking failed"); }
struct Network { Network() { WSADATA w{}; if (WSAStartup(MAKEWORD(2,2), &w)) throw std::runtime_error("audio socket initialization failed"); } ~Network() { WSACleanup(); } };
#else
using Socket = int;
constexpr Socket invalid_socket = -1;
void close_socket(Socket s) { ::close(s); }
bool again() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
void nonblocking(Socket s) { if (fcntl(s, F_SETFL, O_NONBLOCK) < 0) throw std::runtime_error("audio socket nonblocking failed"); }
struct Network {};
#endif
struct OwnedSocket {
    Socket value = invalid_socket;
    ~OwnedSocket() { if (value != invalid_socket) close_socket(value); }
    void reset(Socket socket = invalid_socket) {
        if (value != invalid_socket) close_socket(value);
        value = socket;
    }
};
void configure_client(Socket socket) {
    nonblocking(socket);
    const int one=1, send_bytes=8192;
    if (setsockopt(socket,IPPROTO_TCP,TCP_NODELAY,reinterpret_cast<const char*>(&one),sizeof(one))
        || setsockopt(socket,SOL_SOCKET,SO_SNDBUF,reinterpret_cast<const char*>(&send_bytes),sizeof(send_bytes)))
        throw std::runtime_error("audio socket buffering configuration failed");
}
std::string quote(const std::string& text) {
    std::ostringstream out; out << '"';
    for (unsigned char c : text) {
        if (c == '"' || c == '\\') out << '\\' << char(c);
        else if (c < 32 || c >= 127) out << "\\u00" << std::hex << std::setw(2) << std::setfill('0') << unsigned(c);
        else out << char(c);
    }
    return out.str() + '"';
}
std::string envelope(const std::string& header, const std::vector<std::int16_t>& pcm) {
    std::string result("SELDBG1\0", 8);
    for (auto size : {header.size(), std::size_t(0), pcm.size()*2})
        for (unsigned i=0; i<4; ++i) result += char((size >> (i*8)) & 255);
    result += header;
    for (auto sample : pcm) {
        const auto bits = static_cast<std::uint16_t>(sample);
        result += char(bits & 255); result += char(bits >> 8);
    }
    return result;
}
}
struct DebugAudio::Impl {
    using Clock = std::chrono::steady_clock;
    struct Block { std::uint64_t first; std::vector<std::int16_t> samples; };
    Network network;
    OwnedSocket listener;
    unsigned port = 0;
    std::string token;
    mutable std::mutex mutex;
    std::condition_variable wake;
    std::atomic<bool> stop{false};
    std::thread producer, transport;
    std::shared_ptr<MediaAudioOutput> output;
    std::deque<Block> queue;
    std::uint64_t epoch = 1, sequence = 0, next_frame = 0, dropped = 0, missing = 0, control = 0;
    std::uint64_t requested_frames = 0, supplied_frames = 0;
    bool running = false, connected = false, reset_pending = true, retired = false;
    std::string error;
    Impl() {
        std::random_device random;
        std::ostringstream secret;
        for (unsigned i=0;i<8;++i) secret << std::hex << std::setw(8) << std::setfill('0') << random();
        token = secret.str();
        listener.value = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener.value == invalid_socket) throw std::runtime_error("audio socket creation failed");
        sockaddr_in address{}; address.sin_family=AF_INET; address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
        if (bind(listener.value, reinterpret_cast<sockaddr*>(&address), sizeof(address)) || listen(listener.value, 2))
            throw std::runtime_error("audio loopback listener failed");
#ifdef _WIN32
        int length = sizeof(address);
#else
        socklen_t length = sizeof(address);
#endif
        if (getsockname(listener.value,reinterpret_cast<sockaddr*>(&address),&length)) throw std::runtime_error("audio socket port unavailable");
        port=ntohs(address.sin_port); nonblocking(listener.value);
        try {
            producer=std::thread([this] { produce(); });
            transport=std::thread([this] { serve(); });
        } catch (...) { stop=true;wake.notify_all();if(producer.joinable())producer.join();throw; }
    }
    ~Impl() {
        stop=true;wake.notify_all();
        if(transport.joinable())transport.join();
        if(producer.joinable())producer.join();
        if(output)output->close();
    }
    void barrier() { ++epoch; queue.clear(); reset_pending=true; wake.notify_all(); }
    void fail(const std::string& message) {
        std::lock_guard<std::mutex> lock(mutex);
        error=message.substr(0,2048);running=false;barrier();
    }
    std::string metadata(const char* kind, std::uint64_t first, std::size_t frames) {
        std::ostringstream out;
        out << "{\"protocol\":\"selenis.debug-audio/v1\",\"kind\":" << quote(kind)
            << ",\"epoch\":" << epoch << ",\"sequence\":" << ++sequence
            << ",\"first_frame\":" << first << ",\"frames\":" << frames
            << ",\"control\":" << control
            << ",\"host_clock_frames\":" << requested_frames
            << ",\"sample_rate\":48000,\"channels\":2,\"running\":" << (running?"true":"false")
            << ",\"dropped_frames\":" << dropped << ",\"video_missing_frames\":" << missing
            << ",\"error\":" << (error.empty()?"null":quote(error)) << '}';
        return out.str();
    }
    void produce() noexcept {
        try {
            while(!stop) {
                std::unique_lock<std::mutex> lock(mutex);
                wake.wait(lock,[&] {return stop || (connected && running && output && !retired && error.empty()
                    && requested_frames-supplied_frames>=480);});
                if(stop)break;
                const auto generation=epoch, request_control=control;
                auto selected=output;
                lock.unlock();
                AudioMixResult pcm;
                std::string failure; bool stale=false;
                try { pcm=selected->mix(480); }
                catch(const std::exception& e) { stale=!selected->active();failure=e.what(); }
                const auto video_missing=selected->video_missing_frames();
                lock.lock();
                const auto first=next_frame;
                if(failure.empty()) {
                    next_frame+=480;
                    if(request_control==control)supplied_frames+=480;
                }
                if(generation!=epoch || selected!=output)continue;
                if(!failure.empty()) {
                    if(stale) { retired=true;barrier(); }
                    else { error=failure.substr(0,2048);running=false;barrier(); }
                    continue;
                }
                missing=video_missing;
                if(queue.size()>=8) { dropped+=queue.front().samples.size()/2;queue.pop_front(); }
                queue.push_back({first,std::move(pcm.stereo)});
                wake.notify_all();
            }
        } catch(const std::exception& e) { fail(e.what()); }
    }
    void serve() noexcept {
        try {
            OwnedSocket client;
            std::string input, pending; std::size_t sent=0;
            bool authenticated=false;
            auto accepted=Clock::now();
            const auto disconnect=[&] {
                client.reset();input.clear();pending.clear();sent=0;authenticated=false;
                std::lock_guard<std::mutex> lock(mutex);
                connected=false;running=false;barrier();
            };
            while(!stop) {
                if(client.value==invalid_socket) {
                    const auto socket=accept(listener.value,nullptr,nullptr);
                    if(socket!=invalid_socket) {
                        client.value=socket;configure_client(socket);accepted=Clock::now();
                    } else if(!again())throw std::runtime_error("audio accept failed");
                }
                if(client.value!=invalid_socket) {
                    char bytes[256];
                    const auto count=recv(client.value,bytes,sizeof(bytes),0);
                    if(count==0 || (count<0 && !again())) { disconnect();continue; }
                    if(count>0) {
                        input.append(bytes,static_cast<std::size_t>(count));
                        if(input.size()>256) { disconnect();continue; }
                        std::size_t end;
                        while((end=input.find('\n'))!=std::string::npos) {
                            const auto line=input.substr(0,end);input.erase(0,end+1);
                            if(!authenticated) {
                                if(line!=token) { disconnect();break; }
                                authenticated=true;
                                std::lock_guard<std::mutex> lock(mutex);connected=true;barrier();
                            } else if(line.rfind("RUN ",0)==0 || line.rfind("PAUSE ",0)==0) {
                                const auto id=line.substr(line.find(' ')+1);
                                if(id.empty() || id.size()>15 || id.find_first_not_of("0123456789")!=std::string::npos) { disconnect();break; }
                                const auto request=std::stoull(id);
                                std::lock_guard<std::mutex> lock(mutex);
                                if(request<=control) continue;
                                control=request;requested_frames=supplied_frames=0;
                                running=line.rfind("RUN ",0)==0 && error.empty();barrier();
                            } else if(line.rfind("CLOCK ",0)==0) {
                                std::istringstream fields(line.substr(6));
                                std::uint64_t request=0, frames=0;std::string extra;
                                if(!(fields>>request>>frames) || (fields>>extra) || frames>9007199254740991ULL || frames%480) { disconnect();break; }
                                std::lock_guard<std::mutex> lock(mutex);
                                if(request!=control || !running || frames<requested_frames)continue;
                                if(frames-supplied_frames>48000) {
                                    error="audio host clock exceeded one-second catch-up bound";running=false;barrier();continue;
                                }
                                requested_frames=frames;wake.notify_all();
                            } else { disconnect();break; }
                        }
                    }
                    if(client.value==invalid_socket)continue;
                    if(!authenticated && Clock::now()-accepted>std::chrono::seconds(2)) { disconnect();continue; }
                    // Drain ready envelopes without one timer wait per quantum.
                    // A partial envelope must finish before a reset or newer PCM.
                    while(authenticated && !stop) {
                        if(pending.empty()) {
                            std::lock_guard<std::mutex> lock(mutex);
                            if(reset_pending) { pending=envelope(metadata("reset",next_frame,0),{});reset_pending=false; }
                            else if(!queue.empty()) {
                                auto block=std::move(queue.front());queue.pop_front();
                                pending=envelope(metadata("pcm",block.first,block.samples.size()/2),block.samples);
                            }
                            sent=0;
                        }
                        if(pending.empty())break;
#ifdef _WIN32
                        const auto n=send(client.value,pending.data()+sent,int(pending.size()-sent),0);
#else
                        const auto n=send(client.value,pending.data()+sent,pending.size()-sent,MSG_NOSIGNAL);
#endif
                        if(n>0) { sent+=static_cast<std::size_t>(n);if(sent==pending.size())pending.clear(); }
                        else {
                            if(n==0 || !again())disconnect();
                            break;
                        }
                    }
                }
                std::unique_lock<std::mutex> lock(mutex);
                wake.wait_for(lock,std::chrono::milliseconds(2),[&]{
                    return stop.load() || (authenticated && pending.empty() && (reset_pending || !queue.empty()));
                });
            }
        } catch(const std::exception& e) { fail(e.what()); }
    }
};
DebugAudio::DebugAudio() : impl_(std::make_unique<Impl>()) {}
DebugAudio::~DebugAudio() = default;
std::string DebugAudio::greeting() const {
    return "{\"protocol\":\"selenis.debug-audio/v1\",\"port\":"+std::to_string(impl_->port)+",\"token\":"+quote(impl_->token)+"}";
}
std::string DebugAudio::status() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::ostringstream out;
    out << "{\"independent\":true,\"attached\":" << (impl_->output?"true":"false")
        << ",\"connected\":" << (impl_->connected?"true":"false")
        << ",\"running\":" << (impl_->running?"true":"false")
        << ",\"epoch\":" << impl_->epoch << ",\"produced_frames\":" << impl_->next_frame
        << ",\"dropped_frames\":" << impl_->dropped << ",\"video_missing_frames\":" << impl_->missing
        << ",\"error\":" << (impl_->error.empty()?"null":quote(impl_->error)) << '}';
    return out.str();
}
void DebugAudio::install(std::shared_ptr<MediaAudioOutput> output) {
    std::shared_ptr<MediaAudioOutput> previous;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        previous=std::exchange(impl_->output,std::move(output));
        impl_->retired=false;impl_->error.clear();impl_->missing=0;impl_->barrier();
    }
    if(previous)previous->close();
}
void DebugAudio::detach() { pause();install({}); }
void DebugAudio::pause() {
    std::lock_guard<std::mutex> lock(impl_->mutex);impl_->running=false;impl_->barrier();
}
bool DebugAudio::attached() const { std::lock_guard<std::mutex> lock(impl_->mutex);return bool(impl_->output); }
bool DebugAudio::needs_output() const {
    std::shared_ptr<MediaAudioOutput> current;
    { std::lock_guard<std::mutex> lock(impl_->mutex);current=impl_->output; }
    return current && !current->active();
}
}
