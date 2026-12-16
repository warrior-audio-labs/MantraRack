#include "MantraSocket.hpp"
#include "plugin.hpp"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#ifndef SHUT_RDWR
#define SHUT_RDWR SD_BOTH
#endif
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {
inline int mantraClose(MantraSocketHandle fd) {
#ifdef _WIN32
	return closesocket(fd);
#else
	return ::close(fd);
#endif
}
inline bool mantraInterrupted() {
#ifdef _WIN32
	return WSAGetLastError() == WSAEINTR;
#else
	return errno == EINTR;
#endif
}
inline int mantraPoll(pollfd* fds, unsigned long nfds, int timeout) {
#ifdef _WIN32
	return WSAPoll(fds, nfds, timeout);
#else
	return ::poll(fds, nfds, timeout);
#endif
}
} // namespace

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstring>
#include <map>

namespace {

// Deliberately distinct from the Ableton Remote Script range
// (39031 to 39038), so Mantra for Live and Mantra for Rack can never
// silently answer on each other's ports. The front end endpoint for
// Rack is ws://localhost:39131.
const int kStartPort = 39131;
const int kEndPort = 39138;
const size_t kMaxMessageBytes = 1024 * 1024;
const size_t kMaxHandshakeBytes = 8192;
const char* kAllowedOrigin = "https://mantra.taoflowaudio.com";
const char* kWebSocketGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

std::string toLower(std::string s) {
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
	return s;
}

std::string trim(const std::string& s) {
	size_t start = 0;
	while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start])))
		start++;
	size_t end = s.size();
	while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1])))
		end--;
	return s.substr(start, end - start);
}

bool sendAll(MantraSocketHandle fd, const std::string& data) {
	size_t sent = 0;
	while (sent < data.size()) {
		ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, 0);
		if (n < 0) {
			if (mantraInterrupted())
				continue;
			return false;
		}
		if (n == 0)
			return false;
		sent += static_cast<size_t>(n);
	}
	return true;
}

// Buffered socket reader, so handshake leftovers flow into frame parsing.
struct ConnReader {
	MantraSocketHandle fd = kMantraInvalidSocket;
	std::string buffer;

	bool fill() {
		char chunk[4096];
		ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
		if (n < 0) {
			if (mantraInterrupted())
				return true;
			return false;
		}
		if (n == 0)
			return false;
		buffer.append(chunk, static_cast<size_t>(n));
		return true;
	}

	bool readExact(size_t count, std::string& out) {
		while (buffer.size() < count) {
			if (!fill())
				return false;
		}
		out.assign(buffer.data(), count);
		buffer.erase(0, count);
		return true;
	}

	bool readUntilHeaderEnd(std::string& out) {
		while (true) {
			size_t pos = buffer.find("\r\n\r\n");
			if (pos != std::string::npos) {
				out.assign(buffer.data(), pos + 4);
				buffer.erase(0, pos + 4);
				return true;
			}
			if (buffer.size() > kMaxHandshakeBytes)
				return false;
			if (!fill())
				return false;
		}
	}
};

std::string base64Encode(const std::string& data) {
	static const char* alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string out;
	size_t i = 0;
	while (i < data.size()) {
		unsigned int octet1 = static_cast<unsigned char>(data[i++]);
		unsigned int octet2 = 0;
		unsigned int octet3 = 0;
		bool have2 = i < data.size();
		if (have2)
			octet2 = static_cast<unsigned char>(data[i++]);
		bool have3 = i < data.size();
		if (have3)
			octet3 = static_cast<unsigned char>(data[i++]);
		out += alphabet[octet1 >> 2];
		out += alphabet[((octet1 & 0x03) << 4) | (octet2 >> 4)];
		out += have2 ? alphabet[((octet2 & 0x0f) << 2) | (octet3 >> 6)] : '=';
		out += have3 ? alphabet[octet3 & 0x3f] : '=';
	}
	return out;
}

unsigned int rotateLeft(unsigned int value, unsigned int bits) {
	return (value << bits) | (value >> (32 - bits));
}

// One-shot SHA-1. Inputs here are tiny, the WebSocket accept key material.
std::string sha1(const std::string& input) {
	std::string data = input;
	unsigned long long bitLength = static_cast<unsigned long long>(input.size()) * 8;
	data += static_cast<char>(0x80);
	while ((data.size() % 64) != 56)
		data += '\0';
	for (int i = 7; i >= 0; i--)
		data += static_cast<char>((bitLength >> (i * 8)) & 0xff);

	unsigned int h0 = 0x67452301;
	unsigned int h1 = 0xEFCDAB89;
	unsigned int h2 = 0x98BADCFE;
	unsigned int h3 = 0x10325476;
	unsigned int h4 = 0xC3D2E1F0;

	for (size_t block = 0; block < data.size(); block += 64) {
		unsigned int w[80] = {0};
		for (int i = 0; i < 16; i++) {
			const unsigned char* p = reinterpret_cast<const unsigned char*>(data.data() + block + i * 4);
			w[i] = (static_cast<unsigned int>(p[0]) << 24) | (static_cast<unsigned int>(p[1]) << 16) |
			       (static_cast<unsigned int>(p[2]) << 8) | static_cast<unsigned int>(p[3]);
		}
		for (int i = 16; i < 80; i++)
			w[i] = rotateLeft(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

		unsigned int a = h0, b = h1, c = h2, d = h3, e = h4;
		for (int i = 0; i < 80; i++) {
			unsigned int f, k;
			if (i < 20) {
				f = (b & c) | ((~b) & d);
				k = 0x5A827999;
			}
			else if (i < 40) {
				f = b ^ c ^ d;
				k = 0x6ED9EBA1;
			}
			else if (i < 60) {
				f = (b & c) | (b & d) | (c & d);
				k = 0x8F1BBCDC;
			}
			else {
				f = b ^ c ^ d;
				k = 0xCA62C1D6;
			}
			unsigned int temp = rotateLeft(a, 5) + f + e + k + w[i];
			e = d;
			d = c;
			c = rotateLeft(b, 30);
			b = a;
			a = temp;
		}
		h0 += a;
		h1 += b;
		h2 += c;
		h3 += d;
		h4 += e;
	}

	std::string out;
	unsigned int words[5] = {h0, h1, h2, h3, h4};
	for (unsigned int word : words) {
		for (int i = 3; i >= 0; i--)
			out += static_cast<char>((word >> (i * 8)) & 0xff);
	}
	return out;
}

bool originAllowed(const std::string& originRaw) {
	std::string origin = toLower(trim(originRaw));
	if (origin.empty())
		return true;
	if (origin == kAllowedOrigin)
		return true;
	size_t schemeEnd = origin.find("://");
	if (schemeEnd == std::string::npos)
		return false;
	std::string scheme = origin.substr(0, schemeEnd);
	if (scheme != "http" && scheme != "https" && scheme != "tauri")
		return false;
	std::string rest = origin.substr(schemeEnd + 3);
	size_t hostEnd = rest.find_first_of("/:");
	std::string host = hostEnd == std::string::npos ? rest : rest.substr(0, hostEnd);
	return host == "localhost" || host == "127.0.0.1" || host == "tauri.localhost";
}

} // namespace

MantraSocketServer::MantraSocketServer() = default;

MantraSocketServer::~MantraSocketServer() {
	stop();
}

void MantraSocketServer::setConnectCallback(ConnectCallback callback) {
	connectCallback_ = std::move(callback);
}

void MantraSocketServer::setMessageCallback(MessageCallback callback) {
	messageCallback_ = std::move(callback);
}

bool MantraSocketServer::start() {
	if (running_.load())
		return true;

#ifdef _WIN32
	{
		static std::once_flag wsaOnce;
		std::call_once(wsaOnce, []() {
			WSADATA wsa{};
			WSAStartup(MAKEWORD(2, 2), &wsa);
		});
	}
#endif
	MantraSocketHandle fd = kMantraInvalidSocket;
	int chosenPort = -1;
	for (int port = kStartPort; port <= kEndPort && fd == kMantraInvalidSocket; port++) {
		fd = ::socket(AF_INET, SOCK_STREAM, 0);
		if (fd == kMantraInvalidSocket)
			return false;
		int reuse = 1;
		::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_port = htons(static_cast<uint16_t>(port));
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 && ::listen(fd, 1) == 0) {
			chosenPort = port;
		}
		else {
			mantraClose(fd);
			fd = kMantraInvalidSocket;
		}
	}
	if (fd == kMantraInvalidSocket)
		return false;

	{
		std::lock_guard<std::mutex> lock(outMutex_);
		outQueue_ = std::queue<Outgoing>();
		outStopping_ = false;
	}
	listenFd_.store(fd);
	currentPort_.store(chosenPort);
	running_.store(true);
	sendThread_ = std::thread(&MantraSocketServer::sendLoop, this);
	acceptThread_ = std::thread(&MantraSocketServer::acceptLoop, this);
	INFO("Mantra Rack: listening on 127.0.0.1:%d", chosenPort);
	return true;
}

void MantraSocketServer::stop() {
	if (!acceptThread_.joinable() && !sendThread_.joinable()) {
		running_.store(false);
		return;
	}
	running_.store(false);
	connected_.store(false);
	MantraSocketHandle listenFd = listenFd_.load();
	if (listenFd != kMantraInvalidSocket)
		::shutdown(listenFd, SHUT_RDWR);
	closeClientFd(clientFd_.load());
	{
		std::lock_guard<std::mutex> lock(outMutex_);
		outStopping_ = true;
	}
	outCv_.notify_all();
	if (acceptThread_.joinable())
		acceptThread_.join();
	if (sendThread_.joinable())
		sendThread_.join();
	listenFd_.store(kMantraInvalidSocket);
	currentPort_.store(-1);
}

bool MantraSocketServer::sendText(const std::string& text) {
	if (!running_.load() || !connected_.load())
		return false;
	MantraSocketHandle fd = clientFd_.load();
	if (fd == kMantraInvalidSocket)
		return false;
	{
		std::lock_guard<std::mutex> lock(outMutex_);
		if (outStopping_ || outQueue_.size() >= 32) {
			// Slow or stuck client: drop the connection rather than
			// blocking the caller, mirroring the Remote Script policy.
			closeClientFd(fd);
			return false;
		}
		Outgoing item;
		item.fd = fd;
		item.generation = generation_.load();
		item.text = text;
		outQueue_.push(item);
	}
	outCv_.notify_one();
	return true;
}

void MantraSocketServer::closeClientFd(MantraSocketHandle fd) {
	if (fd == kMantraInvalidSocket)
		return;
	if (clientFd_.load() == fd) {
		clientFd_.store(kMantraInvalidSocket);
		connected_.store(false);
		::shutdown(fd, SHUT_RDWR);
		mantraClose(fd);
	}
}

void MantraSocketServer::sendLoop() {
	while (true) {
		Outgoing item;
		{
			std::unique_lock<std::mutex> lock(outMutex_);
			outCv_.wait(lock, [&] { return outStopping_ || !outQueue_.empty(); });
			if (outQueue_.empty()) {
				if (outStopping_)
					return;
				continue;
			}
			item = outQueue_.front();
			outQueue_.pop();
		}
		if (outStopping_)
			return;
		if (item.fd != clientFd_.load() || item.generation != generation_.load())
			continue;
		std::lock_guard<std::mutex> sendLock(sendMutex_);
		std::string frame;
		frame += static_cast<char>(0x81);
		size_t length = item.text.size();
		if (length <= 125) {
			frame += static_cast<char>(length);
		}
		else if (length <= 65535) {
			frame += static_cast<char>(126);
			frame += static_cast<char>((length >> 8) & 0xff);
			frame += static_cast<char>(length & 0xff);
		}
		else {
			frame += static_cast<char>(127);
			for (int i = 7; i >= 0; i--)
				frame += static_cast<char>((length >> (i * 8)) & 0xff);
		}
		frame += item.text;
		if (!sendAll(item.fd, frame))
			closeClientFd(item.fd);
	}
}

void MantraSocketServer::acceptLoop() {
	MantraSocketHandle fd = listenFd_.load();
	while (running_.load()) {
		pollfd pfd{};
		pfd.fd = fd;
		pfd.events = POLLIN;
		int ready = mantraPoll(&pfd, 1, 200);
		if (ready <= 0)
			continue;
		MantraSocketHandle client = ::accept(fd, nullptr, nullptr);
		if (client == kMantraInvalidSocket)
			continue;
		handleConnection(client);
	}
	if (fd != kMantraInvalidSocket)
		mantraClose(fd);
}

void MantraSocketServer::handleMessage(const std::string& text) {
	json_error_t error{};
	json_t* rootJ = json_loads(text.c_str(), 0, &error);
	if (!rootJ) {
		sendText("{\"type\":\"error\",\"code\":\"BAD_REQUEST\",\"message\":\"Invalid JSON\"}");
		return;
	}
	const char* typeRaw = json_string_value(json_object_get(rootJ, "type"));
	std::string type = typeRaw ? typeRaw : "";
	if (type == "ping") {
		sendText("{\"type\":\"pong\"}");
	}
	else if (type == "intent") {
		if (messageCallback_)
			messageCallback_(text);
	}
	else {
		sendText("{\"type\":\"error\",\"code\":\"BAD_REQUEST\",\"message\":\"Unknown message type\"}");
	}
	json_decref(rootJ);
}

void MantraSocketServer::handleConnection(MantraSocketHandle fd) {
	clientFd_.store(fd);
	unsigned long long generation = generation_.fetch_add(1) + 1;

#ifdef _WIN32
	DWORD timeoutMs = 5000;
	::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
#else
	struct timeval timeout{};
	timeout.tv_sec = 5;
	::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif

	ConnReader reader;
	reader.fd = fd;
	std::string header;
	if (!reader.readUntilHeaderEnd(header)) {
		closeClientFd(fd);
		return;
	}

	std::map<std::string, std::string> headers;
	size_t lineStart = 0;
	while (lineStart < header.size()) {
		size_t lineEnd = header.find("\r\n", lineStart);
		if (lineEnd == std::string::npos)
			break;
		std::string line = header.substr(lineStart, lineEnd - lineStart);
		lineStart = lineEnd + 2;
		size_t colon = line.find(':');
		if (colon == std::string::npos)
			continue;
		headers[toLower(trim(line.substr(0, colon)))] = trim(line.substr(colon + 1));
	}

	auto keyIt = headers.find("sec-websocket-key");
	if (keyIt == headers.end() || keyIt->second.empty() ||
	    !originAllowed(headers.count("origin") ? headers["origin"] : "")) {
		WARN("Mantra Rack: rejecting WebSocket handshake");
		closeClientFd(fd);
		return;
	}

	// RFC 6455: hash the header value text as sent, not its decoded bytes.
	std::string accept = base64Encode(sha1(keyIt->second + kWebSocketGuid));
	std::string response = "HTTP/1.1 101 Switching Protocols\r\n"
	                       "Upgrade: websocket\r\n"
	                       "Connection: Upgrade\r\n"
	                       "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
	if (!sendAll(fd, response)) {
		closeClientFd(fd);
		return;
	}

#ifdef _WIN32
	DWORD noTimeoutMs = 0;
	::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&noTimeoutMs), sizeof(noTimeoutMs));
#else
	struct timeval noTimeout{};
	noTimeout.tv_sec = 0;
	::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &noTimeout, sizeof(noTimeout));
#endif

	connected_.store(true);
	INFO("Mantra Rack: client connected on port %d", currentPort_.load());
	if (connectCallback_)
		connectCallback_();

	std::string assembly;
	bool assembling = false;
	while (running_.load()) {
		std::string first2;
		if (!reader.readExact(2, first2))
			break;
		unsigned char byte1 = static_cast<unsigned char>(first2[0]);
		unsigned char byte2 = static_cast<unsigned char>(first2[1]);
		bool fin = (byte1 & 0x80) != 0;
		int opcode = byte1 & 0x0f;
		bool masked = (byte2 & 0x80) != 0;
		if (!masked)
			break;
		unsigned long long length = byte2 & 0x7f;
		if (length == 126) {
			std::string ext;
			if (!reader.readExact(2, ext))
				break;
			length = (static_cast<unsigned long long>(static_cast<unsigned char>(ext[0])) << 8) |
			         static_cast<unsigned long long>(static_cast<unsigned char>(ext[1]));
		}
		else if (length == 127) {
			std::string ext;
			if (!reader.readExact(8, ext))
				break;
			length = 0;
			for (char ch : ext)
				length = (length << 8) | static_cast<unsigned char>(ch);
		}
		if (length > kMaxMessageBytes || assembly.size() + length > kMaxMessageBytes)
			break;
		std::string maskKey;
		if (!reader.readExact(4, maskKey))
			break;
		std::string payload;
		if (length > 0 && !reader.readExact(static_cast<size_t>(length), payload))
			break;
		for (size_t i = 0; i < payload.size(); i++)
			payload[i] = static_cast<char>(static_cast<unsigned char>(payload[i]) ^
			                                static_cast<unsigned char>(maskKey[i % 4]));

		if (opcode == 0x8) {
			break;
		}
		else if (opcode == 0x9) {
			std::string frame;
			frame += static_cast<char>(0x8a);
			frame += static_cast<char>(payload.size());
			frame += payload;
			std::lock_guard<std::mutex> sendLock(sendMutex_);
			if (!sendAll(fd, frame))
				break;
		}
		else if (opcode == 0x1 || opcode == 0x0) {
			if (opcode == 0x1) {
				assembly = payload;
				assembling = true;
			}
			else {
				if (!assembling)
					break;
				assembly += payload;
			}
			if (fin) {
				std::string complete = assembly;
				assembly.clear();
				assembling = false;
				handleMessage(complete);
				if (!running_.load())
					break;
				// A queued oversized message may have dropped us.
				if (clientFd_.load() != fd)
					break;
			}
		}
		else {
			break;
		}
	}

	connected_.store(false);
	INFO("Mantra Rack: client disconnected");
	closeClientFd(fd);
	(void)generation;
}
