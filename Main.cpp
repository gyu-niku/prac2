#include <iostream>
#include <string>
#include <vector>
#include <map>
#include <mutex>
#include <atomic>
#include <thread>
#include <chrono>
#include <functional>
#include <WinSock2.h>
#include <WS2tcpip.h>
#pragma comment(lib, "Ws2_32.lib")

const int default_port = 49500;
const size_t max_line = 8192;

std::mutex console_mutex;

std::string read_line(const std::string& prompt, const std::string& def = "") {
	std::cout << prompt;
	std::string s;
	std::getline(std::cin, s);
	return s.empty() ? def : s;
}

void print_line(const std::string& text) {
	std::lock_guard<std::mutex> lock(console_mutex);
	std::cout << text << std::endl;
}

void print_error(const std::string& what) {
	int code = WSAGetLastError();
	std::lock_guard<std::mutex> lock(console_mutex);
	std::cout << "ОШИБКА: " << what << "\n" << code << std::endl;
}

bool send_all(SOCKET s, const std::string& data) {
	size_t sent = 0;
	while (sent < data.size()) {
		int n = send(s, data.c_str() + sent, (int)(data.size() - sent), 0);
		if (n <= 0) return false;
		sent += n;
	}
	return true;
}

bool receive_line(SOCKET s, std::string& line) {
	line.clear();
	char ch;
	while (line.size() < max_line) {
		int n = recv(s, &ch, 1, 0);
		if (n <= 0) return false;
		if (ch == '\n') return true;
		if (ch != '\r') line += ch;
	}
	return false;
}

bool has_newline(const std::string& s) {
	return s.find('\n') != std::string::npos || s.find('\r') != std::string::npos;
}

bool valid_field(const std::string& s) {
	return !s.empty() && s.find('|') == std::string::npos && !has_newline(s);
}

bool valid_ip(const std::string& ip) {
	in_addr addr;
	return inet_pton(AF_INET, ip.c_str(), &addr) == 1;
}

struct Packet {
	std::string type, senderId, nickname, payload;
};

bool parse_packet(const std::string& line, Packet& p) {
	std::string parts[6];
	size_t start = 0;
	for (int i = 0; i < 5; i++) {
		size_t pos = line.find('|', start);
		if (pos == std::string::npos) return false;
		parts[i] = line.substr(start, pos - start);
		start = pos + 1;
	}
	parts[5] = line.substr(start);

	if (parts[0] != "ITTOP" || parts[1] != "1") return false;
	if (!valid_field(parts[3]) || !valid_field(parts[4])) return false;
	p.type = parts[2];
	p.senderId = parts[3];
	p.nickname = parts[4];
	p.payload = parts[5];

	if (p.type == "HELLO" || p.type == "BYE" || p.type == "ACK") return p.payload.empty();
	if (p.type == "MSG") return !p.payload.empty() && !has_newline(p.payload);
	return false;
}

std::string make_packet(const std::string& type, const std::string& id,
	const std::string& nickname, const std::string& payload) {
	return "ITTOP|1|" + type + "|" + id + "|" + nickname + "|" + payload;
}

class WsaRuntime {
	bool started_ = false;
public:
	bool init() {
		WSADATA ws_data;
		if (WSAStartup(MAKEWORD(2, 2), &ws_data) != 0) {
			print_error("WSAStartup()");
			return false;
		}
		started_ = true;
		return true;
	}
	~WsaRuntime() {
		if (started_) WSACleanup();
	}
};

class UdpSocket {
	SOCKET socket_ = INVALID_SOCKET;
public:
	~UdpSocket() {
		if (socket_ != INVALID_SOCKET) closesocket(socket_);
	}

	bool init(int port) {
		socket_ = socket(AF_INET, SOCK_DGRAM, 0);
		if (socket_ == INVALID_SOCKET) {
			print_error("создание UDP сокета");
			return false;
		}

		int yes = 1;
		if (setsockopt(socket_, SOL_SOCKET, SO_BROADCAST, (const char*)&yes, sizeof(yes)) != 0) {
			print_error("setsockopt(SO_BROADCAST)");
			return false;
		}
		if (setsockopt(socket_, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes)) != 0) {
			print_error("setsockopt(SO_REUSEADDR)");
			return false;
		}

		sockaddr_in addr;
		ZeroMemory(&addr, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_ANY);
		addr.sin_port = htons(port);
		if (bind(socket_, (sockaddr*)&addr, sizeof(addr)) != 0) {
			print_error("bind() UDP порта");
			return false;
		}
		return true;
	}

	bool send_to(const std::string& ip, int port, const std::string& data) {
		sockaddr_in dest;
		ZeroMemory(&dest, sizeof(dest));
		dest.sin_family = AF_INET;
		dest.sin_port = htons(port);
		if (inet_pton(AF_INET, ip.c_str(), &dest.sin_addr) <= 0) return false;
		int n = sendto(socket_, data.c_str(), (int)data.size(), 0, (sockaddr*)&dest, sizeof(dest));
		return n == (int)data.size();
	}

	bool receive(std::string& data, std::string& ip, int timeout_ms) {
		fd_set read_set;
		FD_ZERO(&read_set);
		FD_SET(socket_, &read_set);
		timeval tv;
		tv.tv_sec = timeout_ms / 1000;
		tv.tv_usec = (timeout_ms % 1000) * 1000;
		if (select(0, &read_set, NULL, NULL, &tv) <= 0) return false;

		char buffer[2048];
		sockaddr_in from;
		ZeroMemory(&from, sizeof(from));
		int from_size = sizeof(from);
		int n = recvfrom(socket_, buffer, sizeof(buffer), 0, (sockaddr*)&from, &from_size);
		if (n <= 0) return false;
		data.assign(buffer, n);

		char ip_buffer[INET_ADDRSTRLEN];
		if (!inet_ntop(AF_INET, &from.sin_addr, ip_buffer, sizeof(ip_buffer))) return false;
		ip = ip_buffer;
		return true;
	}
};

struct Peer {
	std::string id;
	std::string nickname;
	std::string ip;
	std::chrono::steady_clock::time_point last_seen;
};

class PeerManager {
	std::mutex mutex_;
	std::map<std::string, Peer> peers_;
public:
	void update(const std::string& id, const std::string& nickname, const std::string& ip) {
		std::lock_guard<std::mutex> lock(mutex_);
		Peer peer;
		peer.id = id;
		peer.nickname = nickname;
		peer.ip = ip;
		peer.last_seen = std::chrono::steady_clock::now();
		peers_[id] = peer;
	}

	void remove(const std::string& id) {
		std::lock_guard<std::mutex> lock(mutex_);
		peers_.erase(id);
	}

	void remove_expired() {
		auto now = std::chrono::steady_clock::now();
		std::lock_guard<std::mutex> lock(mutex_);
		for (auto it = peers_.begin(); it != peers_.end();) {
			if (now - it->second.last_seen > std::chrono::seconds(10)) it = peers_.erase(it);
			else ++it;
		}
	}

	std::vector<Peer> list() {
		std::lock_guard<std::mutex> lock(mutex_);
		std::vector<Peer> result;
		for (auto& item : peers_) result.push_back(item.second);
		return result;
	}

	bool find(const std::string& id, Peer& peer) {
		std::lock_guard<std::mutex> lock(mutex_);
		auto it = peers_.find(id);
		if (it == peers_.end()) return false;
		peer = it->second;
		return true;
	}
};

class TcpClient {
	SOCKET socket_ = INVALID_SOCKET;
public:
	~TcpClient() {
		if (socket_ != INVALID_SOCKET) closesocket(socket_);
	}

	bool send_message(const Peer& peer, const std::string& id, const std::string& nickname,
		const std::string& message, std::string& response) {
		socket_ = socket(AF_INET, SOCK_STREAM, 0);
		if (socket_ == INVALID_SOCKET) {
			print_error("создание TCP сокета клиента");
			return false;
		}

		int timeout = 3000;
		if (setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout)) != 0) {
			print_error("setsockopt(SO_RCVTIMEO)");
			return false;
		}

		sockaddr_in addr;
		ZeroMemory(&addr, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_port = htons(default_port);
		if (inet_pton(AF_INET, peer.ip.c_str(), &addr.sin_addr) <= 0) {
			print_line("ОШИБКА: неверный IP адрес пользователя");
			return false;
		}
		if (connect(socket_, (sockaddr*)&addr, sizeof(addr)) != 0) {
			print_error("подключение к пользователю");
			return false;
		}

		if (!send_all(socket_, make_packet("MSG", id, nickname, message) + "\n")) {
			print_error("отправка сообщения");
			return false;
		}
		if (!receive_line(socket_, response)) {
			print_error("получение ACK");
			return false;
		}
		return true;
	}
};

class TcpServer {
	SOCKET listen_socket_ = INVALID_SOCKET;
	std::string my_id_, my_nickname_;
public:
	~TcpServer() {
		if (listen_socket_ != INVALID_SOCKET) closesocket(listen_socket_);
	}

	bool init(const std::string& id, const std::string& nickname) {
		my_id_ = id;
		my_nickname_ = nickname;

		listen_socket_ = socket(AF_INET, SOCK_STREAM, 0);
		if (listen_socket_ == INVALID_SOCKET) {
			print_error("создание TCP сокета сервера");
			return false;
		}

		int yes = 1;
		if (setsockopt(listen_socket_, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes)) != 0) {
			print_error("setsockopt(SO_REUSEADDR)");
			return false;
		}

		sockaddr_in addr;
		ZeroMemory(&addr, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_ANY);
		addr.sin_port = htons(default_port);
		if (bind(listen_socket_, (sockaddr*)&addr, sizeof(addr)) != 0) {
			print_error("bind() TCP порта");
			return false;
		}
		if (listen(listen_socket_, SOMAXCONN) != 0) {
			print_error("listen()");
			return false;
		}
		return true;
	}

	void run(const std::atomic<bool>& running) {
		while (running) {
			fd_set read_set;
			FD_ZERO(&read_set);
			FD_SET(listen_socket_, &read_set);
			timeval tv;
			tv.tv_sec = 0;
			tv.tv_usec = 500000;
			int ready = select(0, &read_set, NULL, NULL, &tv);
			if (ready == SOCKET_ERROR) {
				print_error("select() сервера");
				break;
			}
			if (ready == 0) continue;

			sockaddr_in client_addr;
			ZeroMemory(&client_addr, sizeof(client_addr));
			int client_addr_size = sizeof(client_addr);
			SOCKET client = accept(listen_socket_, (sockaddr*)&client_addr, &client_addr_size);
			if (client == INVALID_SOCKET) {
				print_error("accept()");
				continue;
			}

			int timeout = 2000;
			setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));

			std::string line;
			Packet packet;
			if (receive_line(client, line) && parse_packet(line, packet) && packet.type == "MSG") {
				char ip[INET_ADDRSTRLEN];
				inet_ntop(AF_INET, &client_addr.sin_addr, ip, sizeof(ip));
				print_line("\n[Сообщение] " + packet.nickname + " (" + packet.senderId + ", " + ip + "): " + packet.payload);
				if (!send_all(client, make_packet("ACK", my_id_, my_nickname_, "") + "\n"))
					print_error("отправка ACK");
			}
			closesocket(client);
		}
	}
};

class UdpBroadcaster {
	UdpSocket& socket_;
	std::string id_, nickname_, address_;
	std::atomic<bool>& running_;
public:
	UdpBroadcaster(UdpSocket& socket, const std::string& id, const std::string& nickname,
		const std::string& address, std::atomic<bool>& running)
		: socket_(socket), id_(id), nickname_(nickname), address_(address), running_(running) {}

	void run() {
		while (running_) {
			if (!socket_.send_to(address_, default_port, make_packet("HELLO", id_, nickname_, "")))
				print_line("Не удалось отправить UDP HELLO");
			for (int i = 0; i < 30 && running_; i++)
				std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
	}
};

class UdpListener {
	UdpSocket& socket_;
	std::string my_id_;
	PeerManager& peers_;
	std::atomic<bool>& running_;
public:
	UdpListener(UdpSocket& socket, const std::string& id, PeerManager& peers, std::atomic<bool>& running)
		: socket_(socket), my_id_(id), peers_(peers), running_(running) {}

	void run() {
		while (running_) {
			std::string data, ip;
			if (socket_.receive(data, ip, 500)) {
				Packet packet;
				if (parse_packet(data, packet) && packet.senderId != my_id_) {
					if (packet.type == "HELLO") peers_.update(packet.senderId, packet.nickname, ip);
					else if (packet.type == "BYE") peers_.remove(packet.senderId);
				}
			}
			peers_.remove_expired();
		}
	}
};

int main() {
	system("chcp 1251");

	std::string my_id = read_line("Ваш SENDER_ID (например 1205): ");
	std::string nickname = read_line("Ваш никнейм: ");
	std::string broadcast_ip = read_line("Broadcast IP (Enter = 255.255.255.255): ", "255.255.255.255");

	if (!valid_field(my_id) || !valid_field(nickname)) {
		std::cout << "ID и никнейм не должны быть пустыми или содержать |\n";
		system("pause");
		return 1;
	}
	if (!valid_ip(broadcast_ip)) {
		std::cout << "Некорректный IPv4 broadcast-адрес\n";
		system("pause");
		return 1;
	}

	WsaRuntime runtime;
	if (!runtime.init()) {
		system("pause");
		return 1;
	}

	UdpSocket udp;
	if (!udp.init(default_port)) {
		system("pause");
		return 1;
	}

	TcpServer tcp_server;
	if (!tcp_server.init(my_id, nickname)) {
		system("pause");
		return 1;
	}

	PeerManager peers;
	std::atomic<bool> running(true);
	UdpBroadcaster broadcaster(udp, my_id, nickname, broadcast_ip, running);
	UdpListener listener(udp, my_id, peers, running);

	std::thread broadcaster_thread(&UdpBroadcaster::run, &broadcaster);
	std::thread listener_thread(&UdpListener::run, &listener);
	std::thread server_thread(&TcpServer::run, &tcp_server, std::cref(running));

	print_line("Сетевой чат ITTOP запущен. ID=" + my_id + ", ник=" + nickname);
	print_line("Команды: /list | /msg <SENDER_ID> <текст> | /exit");

	std::string command;
	while (std::getline(std::cin, command)) {
		if (command == "/list") {
			std::vector<Peer> users = peers.list();
			std::lock_guard<std::mutex> lock(console_mutex);
			if (users.empty()) std::cout << "Онлайн-пользователей пока нет.\n";
			for (auto& peer : users)
				std::cout << peer.id << " | " << peer.nickname << " | " << peer.ip << ":" << default_port << "\n";
			std::cout.flush();
		}
		else if (command.rfind("/msg ", 0) == 0) {
			std::string rest = command.substr(5);
			size_t space = rest.find(' ');
			if (space == std::string::npos) {
				print_line("Формат: /msg <SENDER_ID> <текст>");
				continue;
			}
			std::string target_id = rest.substr(0, space);
			std::string message = rest.substr(space + 1);
			if (target_id.empty() || message.empty() || has_newline(message)) {
				print_line("Формат: /msg <SENDER_ID> <текст без переноса строки>");
				continue;
			}

			Peer peer;
			if (!peers.find(target_id, peer)) {
				print_line("Пользователь не найден. Выполните /list.");
				continue;
			}

			TcpClient client;
			std::string response;
			if (!client.send_message(peer, my_id, nickname, message, response)) {
				print_line("Не удалось отправить сообщение или получить ACK.");
				continue;
			}

			Packet ack;
			if (parse_packet(response, ack) && ack.type == "ACK")
				print_line("[ACK] Сообщение подтверждено пользователем " + ack.nickname + " (" + ack.senderId + ").");
			else
				print_line("Получен некорректный ответ: " + response);
		}
		else if (command == "/exit") {
			break;
		}
		else if (!command.empty()) {
			print_line("Неизвестная команда. Используйте /list, /msg или /exit.");
		}
	}

	udp.send_to(broadcast_ip, default_port, make_packet("BYE", my_id, nickname, ""));
	running = false;
	broadcaster_thread.join();
	listener_thread.join();
	server_thread.join();

	print_line("Чат завершён.");
}
