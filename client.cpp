// =============================================================================
// client.cpp  –  LAN Quiz Game  (Client)
// Compiler : MinGW GCC 6.3+  (Windows)
// Compile  : g++ client.cpp -o client.exe -lws2_32
// No std::thread / std::mutex / -pthread needed.
//
// PROTOCOL: length-prefixed messages (matches server.cpp)
//   Every message is sent as:
//     [4 bytes = message length, network byte order] [message bytes]
//   This eliminates all "empty line = disconnect" false positives.
// =============================================================================

#include <winsock2.h>
#include <windows.h>

#include <iostream>
#include <string>
#include <cstdio>
#include <cstring>

#pragma comment(lib, "ws2_32.lib")

// ---------------------------------------------------------------------------
// Configuration  –  must match server.cpp
// ---------------------------------------------------------------------------
#define PORT        9090
#define BUFFER_SIZE 4096

// ---------------------------------------------------------------------------
// Globals
// ---------------------------------------------------------------------------
volatile int gRunning = 1;
SOCKET       gSocket  = INVALID_SOCKET;

// ===========================================================================
// PROTOCOL helpers  (identical logic to server.cpp)
// ===========================================================================

static bool sendAll(SOCKET s, const char* buf, int len) {
    int sent = 0;
    while (sent < len) {
        int r = send(s, buf + sent, len - sent, 0);
        if (r == SOCKET_ERROR || r == 0) return false;
        sent += r;
    }
    return true;
}

static bool recvAll(SOCKET s, char* buf, int len) {
    int got = 0;
    while (got < len) {
        int r = recv(s, buf + got, len - got, 0);
        if (r == SOCKET_ERROR || r == 0) return false;
        got += r;
    }
    return true;
}

// Send a length-prefixed message.
static bool sendMsg(SOCKET s, const std::string& msg) {
    if (s == INVALID_SOCKET) return false;
    uint32_t net_len = htonl((uint32_t)msg.size());
    if (!sendAll(s, (char*)&net_len, 4)) return false;
    if (!msg.empty())
        if (!sendAll(s, msg.c_str(), (int)msg.size())) return false;
    return true;
}

// Receive a length-prefixed message.
// Returns true  + fills 'out' on success (even if message is empty string).
// Returns false on disconnect or error.
static bool recvMsg(SOCKET s, std::string& out) {
    uint32_t net_len = 0;
    if (!recvAll(s, (char*)&net_len, 4)) return false;
    uint32_t len = ntohl(net_len);
    if (len == 0) { out = ""; return true; }
    if (len > BUFFER_SIZE) return false;
    out.resize(len);
    if (!recvAll(s, &out[0], (int)len)) return false;
    return true;
}

// ===========================================================================
// THREAD: receive messages from server and print them
//
// With length-prefixed protocol, recvMsg() returns false ONLY on a real
// disconnect or socket error – never on an "empty line". No more false
// disconnects.
// ===========================================================================
DWORD WINAPI receiveLoop(LPVOID param) {
    (void)param;

    while (gRunning) {
        std::string msg;
        if (!recvMsg(gSocket, msg)) {
            // recvMsg returned false  =  genuine disconnect / error
            if (gRunning) {
                std::cout << "\n[CLIENT] Server disconnected. Game over.\n";
                std::cout.flush();
                gRunning = 0;
            }
            break;
        }

        // Print the server's message (may contain embedded newlines – that's fine)
        std::cout << "\n" << msg << "\n";
        std::cout.flush();
    }

    return 0;
}

// ===========================================================================
// MAIN
// ===========================================================================
int main() {
    std::cout << "========================================\n"
              << "   LAN Quiz Game - CLIENT\n"
              << "   Thread model : Windows CreateThread\n"
              << "   Protocol     : length-prefixed messages\n"
              << "========================================\n\n";

    // 1. Server IP
    std::string serverIP;
    std::cout << "Enter server IP (press Enter for 127.0.0.1): ";
    std::getline(std::cin, serverIP);
    if (serverIP.empty()) serverIP = "127.0.0.1";

    // 2. Winsock
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2,2), &wsaData) != 0) {
        std::cerr << "[ERROR] WSAStartup failed.\n"; return 1;
    }

    // 3. Socket
    gSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (gSocket == INVALID_SOCKET) {
        std::cerr << "[ERROR] socket() failed.\n"; WSACleanup(); return 1;
    }

    // 4. Connect
    sockaddr_in sAddr;
    memset(&sAddr, 0, sizeof(sAddr));
    sAddr.sin_family      = AF_INET;
    sAddr.sin_port        = htons(PORT);
    sAddr.sin_addr.s_addr = inet_addr(serverIP.c_str());  // works on all MinGW

    if (sAddr.sin_addr.s_addr == INADDR_NONE) {
        std::cerr << "[ERROR] Invalid IP: " << serverIP << "\n";
        closesocket(gSocket); WSACleanup(); return 1;
    }

    std::cout << "[CLIENT] Connecting to " << serverIP << ":" << PORT << " ...\n";
    if (connect(gSocket, (sockaddr*)&sAddr, sizeof(sAddr)) == SOCKET_ERROR) {
        std::cerr << "[ERROR] connect() failed: " << WSAGetLastError()
                  << "\n  Make sure the server is running first.\n";
        closesocket(gSocket); WSACleanup(); return 1;
    }
    std::cout << "[CLIENT] Connected!\n\n";

    // 5. Receive nickname prompt from server, send nickname back
    std::string prompt;
    if (!recvMsg(gSocket, prompt)) {
        std::cerr << "[ERROR] Server closed connection immediately.\n";
        closesocket(gSocket); WSACleanup(); return 1;
    }
    std::cout << prompt << "\n> ";
    std::cout.flush();

    std::string nickname;
    std::getline(std::cin, nickname);
    if (nickname.empty()) nickname = "Player";

    if (!sendMsg(gSocket, nickname)) {
        std::cerr << "[ERROR] Failed to send nickname.\n";
        closesocket(gSocket); WSACleanup(); return 1;
    }

    // 6. Start background receive thread
    HANDLE hRecv = CreateThread(NULL, 0, receiveLoop, NULL, 0, NULL);
    if (!hRecv) {
        std::cerr << "[ERROR] CreateThread failed: " << GetLastError() << "\n";
        closesocket(gSocket); WSACleanup(); return 1;
    }

    std::cout << "\n[CLIENT] Waiting for quiz to start...\n";
    std::cout << "[CLIENT] Type A / B / C / D when a question appears.\n\n";

    // 7. Input loop
    while (gRunning) {
        std::string answer;
        if (!std::getline(std::cin, answer)) break;
        if (!gRunning) break;
        if (answer.empty()) continue;

        char choice = (char)toupper((unsigned char)answer[0]);
        if (choice != 'A' && choice != 'B' && choice != 'C' && choice != 'D') {
            std::cout << "[CLIENT] Invalid! Enter A, B, C, or D.\n";
            continue;
        }

        if (!sendMsg(gSocket, std::string(1, choice))) {
            gRunning = 0; break;
        }
    }

    // 8. Cleanup
    gRunning = 0;
    shutdown(gSocket, SD_BOTH);
    WaitForSingleObject(hRecv, 3000);
    CloseHandle(hRecv);
    closesocket(gSocket);
    WSACleanup();

    std::cout << "\n[CLIENT] Disconnected. Thanks for playing!\n";
    std::cout << "Press Enter to exit...";
    std::cin.get();
    return 0;
}