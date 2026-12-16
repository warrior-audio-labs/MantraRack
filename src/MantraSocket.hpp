#pragma once

#include <condition_variable>
#include <functional>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <atomic>

#ifdef _WIN32
#include <winsock2.h>
using MantraSocketHandle = SOCKET;
static const MantraSocketHandle kMantraInvalidSocket = INVALID_SOCKET;
#else
using MantraSocketHandle = int;
static const MantraSocketHandle kMantraInvalidSocket = -1;
#endif

// Loopback WebSocket server speaking the Mantra Remote Script wire shape:
// ports 39031 to 39038 on 127.0.0.1, JSON text messages, ping and pong.
// Text messages other than ping (in practice, intent envelopes) are handed
// to the message callback, which must be safe to call from a socket thread.
// Sending is queued onto a sender thread, so callers on the Rack UI thread
// never block on socket writes.
struct MantraSocketServer {
	using ConnectCallback = std::function<void()>;
	using MessageCallback = std::function<void(const std::string&)>;

	MantraSocketServer();
	~MantraSocketServer();

	// Callbacks must be set before start().
	void setConnectCallback(ConnectCallback callback);
	void setMessageCallback(MessageCallback callback);

	// Bind the first free port in the range, spawn threads. Returns false
	// if every port is taken or setup fails.
	bool start();
	// Stop threads and close sockets. Safe to call when not running.
	void stop();

	bool isRunning() const { return running_; }
	bool isConnected() const { return connected_; }
	int port() const { return currentPort_.load(); }

	// Queue a text message for the current client. Returns false when not
	// running, not connected, or the bounded queue is full, in which case
	// the client is disconnected rather than blocking the caller.
	bool sendText(const std::string& text);

private:
	struct Outgoing {
		MantraSocketHandle fd = kMantraInvalidSocket;
		unsigned long long generation = 0;
		std::string text;
	};

	ConnectCallback connectCallback_;
	MessageCallback messageCallback_;

	std::atomic<bool> running_{false};
	std::atomic<bool> connected_{false};
	std::atomic<int> currentPort_{-1};
	std::atomic<MantraSocketHandle> listenFd_{kMantraInvalidSocket};
	std::atomic<MantraSocketHandle> clientFd_{kMantraInvalidSocket};
	std::atomic<unsigned long long> generation_{0};

	std::thread acceptThread_;
	std::thread sendThread_;

	std::mutex outMutex_;
	std::condition_variable outCv_;
	std::queue<Outgoing> outQueue_;
	bool outStopping_ = false;

	std::mutex sendMutex_;

	void acceptLoop();
	void sendLoop();
	void handleConnection(MantraSocketHandle fd);
	void handleMessage(const std::string& text);
	void closeClientFd(MantraSocketHandle fd);
};
