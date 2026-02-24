// =============================================================================
// server.cpp  –  LAN Quiz Game  (Server)
// Compiler : MinGW GCC 6.3+  (Windows)
// Compile  : g++ server.cpp -o server.exe -lws2_32
// No std::thread / std::mutex / -pthread needed.
//
// PROTOCOL FIX (root cause of all previous disconnects):
//   Previous code used bare '\n'-terminated messages. Any message that
//   STARTED with '\n' (e.g. "\n=== QUIZ STARTS ===") caused recvLine() on the
//   client to immediately return "" for the leading empty line, which the
//   receive thread misread as a server disconnect.
//
//   Fix: every message is now sent as:  4-byte length (network byte order)
//        followed by the raw message bytes.  The client reads exactly that
//        many bytes – no ambiguity, no false disconnects.
// =============================================================================

#include <winsock2.h>
#include <windows.h>

#include <iostream>
#include <string>
#include <vector>
#include <sstream>
#include <cstdio>
#include <cstring>

#pragma comment(lib, "ws2_32.lib")

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
static std::string intToStr(int n) {
    char buf[32]; sprintf(buf, "%d", n); return std::string(buf);
}

// ---------------------------------------------------------------------------
// Configuration  –  edit PORT here; client.cpp uses the same value
// ---------------------------------------------------------------------------
#define PORT              9090
#define MAX_CLIENTS       5
#define MIN_PLAYERS       3
#define BUFFER_SIZE       4096
#define TOTAL_QUESTIONS   5
#define ANSWER_TIME_SEC   10
#define LOBBY_WAIT_SEC    15   // extra seconds to wait after MIN_PLAYERS join

// ---------------------------------------------------------------------------
// Data structures
// ---------------------------------------------------------------------------
struct Player {
    SOCKET      socket;
    std::string name;
    int         score;
    bool        answered;
    char        lastAnswer;
};

struct Question {
    std::string question;
    std::string options[4];
    char        correct;
};

// ---------------------------------------------------------------------------
// Globals
// ---------------------------------------------------------------------------
std::vector<Player*> players;
CRITICAL_SECTION     playerCS;
CRITICAL_SECTION     consoleCS;

// ---------------------------------------------------------------------------
// Question bank
// ---------------------------------------------------------------------------
Question questions[TOTAL_QUESTIONS] = {
    { "What does CPU stand for?",
      {"A) Central Process Unit","B) Central Processing Unit",
       "C) Computer Personal Unit","D) Central Peripheral Unit"}, 'B' },
    { "Which data structure uses FIFO order?",
      {"A) Stack","B) Tree","C) Queue","D) Graph"}, 'C' },
    { "Time complexity of Binary Search?",
      {"A) O(n)","B) O(n^2)","C) O(n log n)","D) O(log n)"}, 'D' },
    { "Which keyword allocates dynamic memory in C++?",
      {"A) malloc","B) alloc","C) new","D) create"}, 'C' },
    { "What does HTTP stand for?",
      {"A) HyperText Transfer Protocol","B) High Transfer Text Protocol",
       "C) HyperText Transmission Process","D) Hosted Text Transfer Protocol"}, 'A' }
};

// ===========================================================================
// PROTOCOL: length-prefixed send / recv
//
//  sendMsg(sock, text)
//      Sends: [4 bytes = length in network byte order] [length bytes of text]
//
//  recvMsg(sock, &out)
//      Reads the 4-byte header, then reads exactly that many bytes.
//      Returns true on success, false on disconnect/error.
//
// This completely eliminates the "\n empty-line = disconnect" bug.
// ===========================================================================

// Send all bytes of 'data' – loops until done or error.
static bool sendAll(SOCKET s, const char* buf, int len) {
    int sent = 0;
    while (sent < len) {
        int r = send(s, buf + sent, len - sent, 0);
        if (r == SOCKET_ERROR || r == 0) return false;
        sent += r;
    }
    return true;
}

// Receive exactly 'len' bytes into buf.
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

// Receive a length-prefixed message. Returns false on disconnect/error.
static bool recvMsg(SOCKET s, std::string& out) {
    uint32_t net_len = 0;
    if (!recvAll(s, (char*)&net_len, 4)) return false;
    uint32_t len = ntohl(net_len);
    if (len == 0) { out = ""; return true; }
    if (len > BUFFER_SIZE) return false;   // sanity guard
    out.resize(len);
    if (!recvAll(s, &out[0], (int)len)) return false;
    return true;
}

// ---------------------------------------------------------------------------
// Utilities
// ---------------------------------------------------------------------------

void serverLog(const std::string& msg) {
    EnterCriticalSection(&consoleCS);
    std::cout << "[SERVER] " << msg << std::endl;
    LeaveCriticalSection(&consoleCS);
}

void broadcast(const std::string& msg) {
    EnterCriticalSection(&playerCS);
    for (int i = 0; i < (int)players.size(); i++)
        sendMsg(players[i]->socket, msg);
    LeaveCriticalSection(&playerCS);
}

std::string buildLeaderboard() {
    std::vector<Player*> sorted;
    EnterCriticalSection(&playerCS);
    sorted = players;
    LeaveCriticalSection(&playerCS);

    for (int i = 0; i < (int)sorted.size(); i++)
        for (int j = i+1; j < (int)sorted.size(); j++)
            if (sorted[j]->score > sorted[i]->score) {
                Player* t = sorted[i]; sorted[i] = sorted[j]; sorted[j] = t;
            }

    std::ostringstream oss;
    oss << "\n===== LEADERBOARD =====\n";
    for (int r = 0; r < (int)sorted.size(); r++)
        oss << "  " << (r+1) << ". " << sorted[r]->name
            << "  -  " << sorted[r]->score << " pts\n";
    oss << "=======================";
    return oss.str();
}

// ===========================================================================
// THREAD: collect nickname for one player
// ===========================================================================
DWORD WINAPI handleClientSetup(LPVOID param) {
    Player* player = (Player*)param;

    sendMsg(player->socket, "Welcome to LAN Quiz!\nEnter your nickname:");

    std::string name;
    if (!recvMsg(player->socket, name) || name.empty()) {
        serverLog("A client disconnected before sending a nickname.");
        EnterCriticalSection(&playerCS);
        closesocket(player->socket);
        player->socket = INVALID_SOCKET;
        LeaveCriticalSection(&playerCS);
        return 0;
    }

    // Trim
    size_t first = name.find_first_not_of(" \t\r\n");
    size_t last  = name.find_last_not_of(" \t\r\n");
    name = (first == std::string::npos) ? "Anonymous"
                                        : name.substr(first, last - first + 1);
    if (name.empty()) name = "Anonymous";

    EnterCriticalSection(&playerCS);
    player->name = name;
    LeaveCriticalSection(&playerCS);

    serverLog("Player joined: " + name);
    sendMsg(player->socket, "Hello, " + name + "! Waiting for other players...");
    return 0;
}

// ===========================================================================
// THREAD: collect one player's answer for the current question
// ===========================================================================
DWORD WINAPI collectAnswer(LPVOID param) {
    Player* player = (Player*)param;

    std::string ans;
    if (!recvMsg(player->socket, ans) || ans.empty()) return 0;

    char choice = (char)toupper((unsigned char)ans[0]);
    if (choice == 'A' || choice == 'B' || choice == 'C' || choice == 'D') {
        EnterCriticalSection(&playerCS);
        player->answered   = true;
        player->lastAnswer = choice;
        LeaveCriticalSection(&playerCS);
    } else {
        sendMsg(player->socket, "Invalid input! Only A / B / C / D.");
    }
    return 0;
}

// ===========================================================================
// QUIZ ENGINE
// ===========================================================================
void runQuiz() {
    serverLog("Quiz starting with " + intToStr((int)players.size()) + " players!");

    broadcast("========================================\n"
              "   QUIZ IS STARTING NOW!  Good luck!\n"
              "   " + intToStr(ANSWER_TIME_SEC) + " seconds per question.\n"
              "========================================");
    Sleep(2000);

    for (int qi = 0; qi < TOTAL_QUESTIONS; qi++) {
        Question& q = questions[qi];

        // Reset flags
        EnterCriticalSection(&playerCS);
        for (int i = 0; i < (int)players.size(); i++) {
            players[i]->answered   = false;
            players[i]->lastAnswer = ' ';
        }
        LeaveCriticalSection(&playerCS);

        // Build question text (no leading newline – safe now anyway)
        std::ostringstream qMsg;
        qMsg << "--- Question " << (qi+1) << " of " << TOTAL_QUESTIONS << " ---\n";
        qMsg << q.question << "\n";
        for (int i = 0; i < 4; i++) qMsg << "  " << q.options[i] << "\n";
        qMsg << "[" << ANSWER_TIME_SEC << " seconds: enter A / B / C / D]";

        serverLog("Broadcasting Question " + intToStr(qi+1));
        broadcast(qMsg.str());

        // Spawn one answer thread per player
        HANDLE answerHandles[MAX_CLIENTS];
        int    threadCount = 0;

        EnterCriticalSection(&playerCS);
        for (int i = 0; i < (int)players.size() && threadCount < MAX_CLIENTS; i++) {
            if (players[i]->socket == INVALID_SOCKET) continue;

            DWORD tvMs = (DWORD)(ANSWER_TIME_SEC * 1000);
            setsockopt(players[i]->socket, SOL_SOCKET, SO_RCVTIMEO,
                       (char*)&tvMs, sizeof(tvMs));

            HANDLE h = CreateThread(NULL, 0, collectAnswer,
                                    (LPVOID)players[i], 0, NULL);
            if (h != NULL) answerHandles[threadCount++] = h;
        }
        LeaveCriticalSection(&playerCS);

        if (threadCount > 0) {
            WaitForMultipleObjects((DWORD)threadCount, answerHandles, TRUE,
                                   (DWORD)((ANSWER_TIME_SEC + 2) * 1000));
            for (int i = 0; i < threadCount; i++) CloseHandle(answerHandles[i]);
        }

        // Remove timeout
        EnterCriticalSection(&playerCS);
        for (int i = 0; i < (int)players.size(); i++) {
            if (players[i]->socket != INVALID_SOCKET) {
                DWORD noT = 0;
                setsockopt(players[i]->socket, SOL_SOCKET, SO_RCVTIMEO,
                           (char*)&noT, sizeof(noT));
            }
        }
        LeaveCriticalSection(&playerCS);

        // Grade
        broadcast("Time's up!  Correct answer: " + std::string(1, q.correct));

        EnterCriticalSection(&playerCS);
        for (int i = 0; i < (int)players.size(); i++) {
            Player* p = players[i];
            if (p->socket == INVALID_SOCKET) continue;
            if (!p->answered) {
                sendMsg(p->socket, "  You did not answer in time.");
            } else if (p->lastAnswer == q.correct) {
                p->score += 10;
                sendMsg(p->socket, "  CORRECT! +10 pts  |  Your score: " +
                        intToStr(p->score));
                serverLog(p->name + " correct.");
            } else {
                sendMsg(p->socket, "  Wrong. (" + std::string(1,p->lastAnswer) +
                        ")  Your score: " + intToStr(p->score));
                serverLog(p->name + " wrong.");
            }
        }
        LeaveCriticalSection(&playerCS);

        Sleep(500);
        broadcast(buildLeaderboard());
        Sleep(2000);
    }

    // Final results
    serverLog("Quiz over. Calculating results...");
    int topScore = -1;
    std::vector<std::string> winners;

    EnterCriticalSection(&playerCS);
    for (int i = 0; i < (int)players.size(); i++)
        if (players[i]->score > topScore) topScore = players[i]->score;
    for (int i = 0; i < (int)players.size(); i++)
        if (players[i]->score == topScore)
            winners.push_back(players[i]->name);
    LeaveCriticalSection(&playerCS);

    broadcast("========================================\n"
              "            FINAL RESULTS\n"
              "========================================");
    broadcast(buildLeaderboard());

    std::ostringstream ann;
    if ((int)winners.size() == 1)
        ann << "WINNER: " << winners[0] << " with " << topScore << " points!  Congratulations!";
    else {
        ann << "IT'S A TIE!  Winners: ";
        for (int i = 0; i < (int)winners.size(); i++) {
            if (i) ann << ", ";
            ann << winners[i];
        }
        ann << "  (" << topScore << " pts each)";
    }
    broadcast(ann.str());
    broadcast("Thank you for playing!  Server closing now...");

    serverLog("Closing all client connections...");
    Sleep(2000);

    EnterCriticalSection(&playerCS);
    for (int i = 0; i < (int)players.size(); i++) {
        if (players[i]->socket != INVALID_SOCKET) {
            closesocket(players[i]->socket);
            players[i]->socket = INVALID_SOCKET;
        }
    }
    LeaveCriticalSection(&playerCS);
}

// ===========================================================================
// MAIN
// ===========================================================================
int main() {
    std::cout << "========================================\n"
              << "   LAN Quiz Game - SERVER\n"
              << "   Port    : " << PORT << "\n"
              << "   Players : " << MIN_PLAYERS << " min, "
                                 << MAX_CLIENTS << " max\n"
              << "   Threads : CreateThread + CRITICAL_SECTION\n"
              << "   Protocol: length-prefixed messages\n"
              << "========================================\n\n";

    InitializeCriticalSection(&playerCS);
    InitializeCriticalSection(&consoleCS);

    // Winsock
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2,2), &wsaData) != 0) {
        std::cerr << "[ERROR] WSAStartup failed.\n"; return 1;
    }
    serverLog("Winsock initialized.");

    // Socket
    SOCKET serverSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (serverSock == INVALID_SOCKET) {
        std::cerr << "[ERROR] socket() failed.\n"; WSACleanup(); return 1;
    }
    int opt = 1;
    setsockopt(serverSock, SOL_SOCKET, SO_REUSEADDR, (char*)&opt, sizeof(opt));

    // Bind
    sockaddr_in sAddr;
    memset(&sAddr, 0, sizeof(sAddr));
    sAddr.sin_family      = AF_INET;
    sAddr.sin_addr.s_addr = INADDR_ANY;
    sAddr.sin_port        = htons(PORT);
    if (bind(serverSock, (sockaddr*)&sAddr, sizeof(sAddr)) == SOCKET_ERROR) {
        std::cerr << "[ERROR] bind() failed: " << WSAGetLastError() << "\n";
        closesocket(serverSock); WSACleanup(); return 1;
    }
    serverLog("Bound to port " + intToStr(PORT) + ".");

    // Listen
    if (listen(serverSock, MAX_CLIENTS) == SOCKET_ERROR) {
        std::cerr << "[ERROR] listen() failed.\n";
        closesocket(serverSock); WSACleanup(); return 1;
    }
    serverLog("Listening. Need " + intToStr(MIN_PLAYERS) + " players minimum.\n");

    // -----------------------------------------------------------------------
    // ACCEPT PHASE A: wait until MIN_PLAYERS sockets connected
    // -----------------------------------------------------------------------
    HANDLE setupHandles[MAX_CLIENTS];
    int    setupCount     = 0;
    int    connectedCount = 0;

    serverLog("Waiting for players to connect...");

    while (connectedCount < MIN_PLAYERS) {
        fd_set rs; FD_ZERO(&rs); FD_SET(serverSock, &rs);
        struct timeval tv; tv.tv_sec = 1; tv.tv_usec = 0;
        if (select(0, &rs, NULL, NULL, &tv) <= 0) continue;

        sockaddr_in cAddr; int cLen = sizeof(cAddr);
        SOCKET cSock = accept(serverSock, (sockaddr*)&cAddr, &cLen);
        if (cSock == INVALID_SOCKET) continue;

        if (connectedCount >= MAX_CLIENTS) {
            sendMsg(cSock, "Server is full. Goodbye!");
            closesocket(cSock); continue;
        }

        serverLog("Connection from " + std::string(inet_ntoa(cAddr.sin_addr)) +
                  "  [" + intToStr(connectedCount+1) + "/" + intToStr(MAX_CLIENTS) + "]");

        Player* p     = new Player();
        p->socket     = cSock;
        p->score      = 0;
        p->answered   = false;
        p->lastAnswer = ' ';

        EnterCriticalSection(&playerCS);
        players.push_back(p);
        LeaveCriticalSection(&playerCS);

        HANDLE h = CreateThread(NULL, 0, handleClientSetup, (LPVOID)p, 0, NULL);
        if (h && setupCount < MAX_CLIENTS) setupHandles[setupCount++] = h;
        connectedCount++;
    }

    // -----------------------------------------------------------------------
    // ACCEPT PHASE B: lobby window for extra players
    // -----------------------------------------------------------------------
    serverLog("Minimum players connected! Lobby open for " +
              intToStr(LOBBY_WAIT_SEC) + " more seconds...");

    DWORD lobbyEnd = GetTickCount() + (DWORD)(LOBBY_WAIT_SEC * 1000);
    while (connectedCount < MAX_CLIENTS) {
        DWORD now = GetTickCount();
        if (now >= lobbyEnd) break;

        fd_set rs; FD_ZERO(&rs); FD_SET(serverSock, &rs);
        struct timeval tv; tv.tv_sec = 0; tv.tv_usec = 500000;
        if (select(0, &rs, NULL, NULL, &tv) <= 0) continue;

        sockaddr_in cAddr; int cLen = sizeof(cAddr);
        SOCKET cSock = accept(serverSock, (sockaddr*)&cAddr, &cLen);
        if (cSock == INVALID_SOCKET) continue;

        serverLog("Late connection from " + std::string(inet_ntoa(cAddr.sin_addr)) +
                  "  [" + intToStr(connectedCount+1) + "/" + intToStr(MAX_CLIENTS) + "]");

        Player* p     = new Player();
        p->socket     = cSock;
        p->score      = 0;
        p->answered   = false;
        p->lastAnswer = ' ';

        EnterCriticalSection(&playerCS);
        players.push_back(p);
        LeaveCriticalSection(&playerCS);

        HANDLE h = CreateThread(NULL, 0, handleClientSetup, (LPVOID)p, 0, NULL);
        if (h && setupCount < MAX_CLIENTS) setupHandles[setupCount++] = h;
        connectedCount++;
    }

    closesocket(serverSock);   // stop accepting new connections
    serverLog("Lobby closed. " + intToStr(connectedCount) + " player(s) connected.");

    // -----------------------------------------------------------------------
    // PHASE C: wait for ALL nickname threads to finish
    // This is the critical synchronisation point. We do NOT proceed until
    // every player->name has been written by its setup thread.
    // -----------------------------------------------------------------------
    if (setupCount > 0) {
        serverLog("Waiting for all players to enter nicknames...");
        WaitForMultipleObjects((DWORD)setupCount, setupHandles, TRUE, 30000);
        for (int i = 0; i < setupCount; i++) CloseHandle(setupHandles[i]);
        serverLog("All nickname threads finished.");
    }

    // -----------------------------------------------------------------------
    // PHASE D: prune disconnected players, verify minimum
    // -----------------------------------------------------------------------
    EnterCriticalSection(&playerCS);
    std::vector<Player*> valid;
    for (int i = 0; i < (int)players.size(); i++) {
        if (players[i]->socket != INVALID_SOCKET && !players[i]->name.empty()) {
            valid.push_back(players[i]);
        } else {
            if (players[i]->socket != INVALID_SOCKET)
                closesocket(players[i]->socket);
            delete players[i];
        }
    }
    players = valid;
    int finalCount = (int)players.size();
    LeaveCriticalSection(&playerCS);

    serverLog(intToStr(finalCount) + " valid player(s) ready.");

    if (finalCount < MIN_PLAYERS) {
        serverLog("Not enough players (" + intToStr(finalCount) + "). Shutting down.");
        WSACleanup();
        DeleteCriticalSection(&playerCS);
        DeleteCriticalSection(&consoleCS);
        return 1;
    }

    // Countdown
    broadcast("All players registered! Quiz starts in 5 seconds...\nGet ready!");
    serverLog("Quiz starts in 5 seconds!");
    Sleep(5000);

    // Run quiz
    runQuiz();

    // Cleanup
    WSACleanup();
    EnterCriticalSection(&playerCS);
    for (int i = 0; i < (int)players.size(); i++) delete players[i];
    players.clear();
    LeaveCriticalSection(&playerCS);
    DeleteCriticalSection(&playerCS);
    DeleteCriticalSection(&consoleCS);

    serverLog("Server shut down cleanly. Goodbye!");
    return 0;
}