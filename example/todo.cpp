// Redis-backed CLI todo app with register / login / logout.
//
// Redis keys:
//   user:<username>   -> JSON {"username","salt","password_hash"}
//   todos:<username>  -> JSON {"next_id": N, "items":[{"id","title","done"}, ...]}
//
// Dependencies: nlohmann/json (https://github.com/nlohmann/json)

#include "../include/client.hpp"

#include <nlohmann/json.hpp>

#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <vector>

using json = nlohmann::json;

// ---------------------------------------------------------------------------
// Redis helpers
// ---------------------------------------------------------------------------

// NOTE: if RespBulkStr in resp.hpp is not constructible directly from a
// std::string, adjust this single helper.
static RespBulkStr bulk(const std::string& s) { return RespBulkStr(s); }

// The SDK has no del(), so we go through sendCmd: DEL <key>
static void redisDel(Client& client, const std::string& key) {
    client.sendCmd({bulk("DEL"), bulk(key)});
}

static std::string userKey(const std::string& u) { return "user:" + u; }
static std::string todosKey(const std::string& u) { return "todos:" + u; }

// ---------------------------------------------------------------------------
// Terminal / input helpers
// ---------------------------------------------------------------------------

static std::string prompt(const std::string& label) {
    std::cout << label << std::flush;
    std::string line;
    std::getline(std::cin, line);
    return line;
}

static std::string promptPassword(const std::string& label) {
    std::cout << label << std::flush;
    termios oldt{};
    const bool tty = isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &oldt) == 0;
    if (tty) {
        termios newt = oldt;
        newt.c_lflag &= ~static_cast<tcflag_t>(ECHO);
        tcsetattr(STDIN_FILENO, TCSANOW, &newt);
    }
    std::string pw;
    std::getline(std::cin, pw);
    if (tty) {
        tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
        std::cout << "\n";
    }
    return pw;
}

static std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static bool validUsername(const std::string& u) {
    if (u.size() < 3 || u.size() > 32) return false;
    return std::all_of(u.begin(), u.end(),
                       [](unsigned char c) { return std::isalnum(c) || c == '_'; });
}

// ---------------------------------------------------------------------------
// Auth
// ---------------------------------------------------------------------------

static std::string randomSalt() {
    std::random_device rd;
    std::string salt;
    char buf[3];
    for (int i = 0; i < 16; ++i) {
        std::snprintf(buf, sizeof(buf), "%02x", rd() & 0xff);
        salt += buf;
    }
    return salt;
}

static bool registerUser(Client& client, const std::string& username, const std::string& password) {
    std::cout << "Validating username" << std::endl;
    if (!validUsername(username)) {
        std::cout << "Username must be 3-32 chars: letters, digits or underscore.\n";
        return false;
    }
    std::cout << "Validating password" << std::endl;
    if (password.size() < 6) {
        std::cout << "Password must be at least 6 characters.\n";
        return false;
    }
    std::cout << "Fetching the user" << std::endl;
    if (client.get(userKey(username)).has_value()) {
        std::cout << "That username is already taken.\n";
        return false;
    }
    const std::string salt = randomSalt();
    json user = {{"username", username},
                 {"salt", salt},
                 {"password_hash", password}};
    client.set(userKey(username), user.dump());
    return true;
}

static bool verifyLogin(Client& client, const std::string& username, const std::string& password) {
    auto raw = client.get(userKey(username));
    if (!raw) return false;
    try {
        json user = json::parse(*raw);
        return user.at("password_hash").get<std::string>() == password;
    } catch (const json::exception&) {
        return false;
    }
}

// ---------------------------------------------------------------------------
// Todo storage
// ---------------------------------------------------------------------------

static json loadTodos(Client& client, const std::string& username) {
    auto raw = client.get(todosKey(username));
    if (raw) {
        try {
            json j = json::parse(*raw);
            if (j.contains("items") && j.contains("next_id")) return j;
        } catch (const json::exception&) {
            std::cerr << "Warning: stored todos were corrupted; starting fresh.\n";
        }
    }
    return json{{"next_id", 1}, {"items", json::array()}};
}

static void saveTodos(Client& client, const std::string& username, const json& todos) {
    client.set(todosKey(username), todos.dump());
}

static void cmdAdd(Client& client, const std::string& user, const std::string& title) {
    if (title.empty()) {
        std::cout << "Usage: add <title>\n";
        return;
    }
    json todos = loadTodos(client, user);
    int id = todos["next_id"].get<int>();
    todos["items"].push_back({{"id", id}, {"title", title}, {"done", false}});
    todos["next_id"] = id + 1;
    saveTodos(client, user, todos);
    std::cout << "Added #" << id << ": " << title << "\n";
}

static void cmdList(Client& client, const std::string& user) {
    json todos = loadTodos(client, user);
    if (todos["items"].empty()) {
        std::cout << "No todos yet. Use 'add <title>' to create one.\n";
        return;
    }
    for (const auto& t : todos["items"]) {
        std::cout << (t["done"].get<bool>() ? "[x] " : "[ ] ") << "#" << t["id"].get<int>() << "  "
                  << t["title"].get<std::string>() << "\n";
    }
}

static std::optional<int> parseId(const std::string& s) {
    try {
        size_t pos = 0;
        int id = std::stoi(s, &pos);
        if (pos != s.size()) return std::nullopt;
        return id;
    } catch (...) {
        return std::nullopt;
    }
}

static void cmdSetDone(Client& client, const std::string& user, const std::string& arg, bool done) {
    auto id = parseId(arg);
    if (!id) {
        std::cout << "Usage: " << (done ? "done" : "undone") << " <id>\n";
        return;
    }
    json todos = loadTodos(client, user);
    for (auto& t : todos["items"]) {
        if (t["id"].get<int>() == *id) {
            t["done"] = done;
            saveTodos(client, user, todos);
            std::cout << "Todo #" << *id << (done ? " marked done.\n" : " marked not done.\n");
            return;
        }
    }
    std::cout << "No todo with id " << *id << ".\n";
}

static void cmdRemove(Client& client, const std::string& user, const std::string& arg) {
    auto id = parseId(arg);
    if (!id) {
        std::cout << "Usage: remove <id>\n";
        return;
    }
    json todos = loadTodos(client, user);
    auto& items = todos["items"];
    auto it = std::find_if(items.begin(), items.end(),
                           [&](const json& t) { return t["id"].get<int>() == *id; });
    if (it == items.end()) {
        std::cout << "No todo with id " << *id << ".\n";
        return;
    }
    items.erase(it);
    saveTodos(client, user, todos);
    std::cout << "Removed todo #" << *id << ".\n";
}

static void cmdClear(Client& client, const std::string& user) {
    if (prompt("Delete ALL your todos? (y/N): ") != "y") {
        std::cout << "Cancelled.\n";
        return;
    }
    redisDel(client, todosKey(user));
    std::cout << "All todos deleted.\n";
}

static bool cmdDeleteAccount(Client& client, const std::string& user) {
    if (prompt("Permanently delete account '" + user + "' and all its todos? (y/N): ") != "y") {
        std::cout << "Cancelled.\n";
        return false;
    }
    const std::string pw = promptPassword("Confirm password: ");
    if (!verifyLogin(client, user, pw)) {
        std::cout << "Wrong password. Account not deleted.\n";
        return false;
    }
    redisDel(client, todosKey(user));
    redisDel(client, userKey(user));
    std::cout << "Account deleted.\n";
    return true;
}

// ---------------------------------------------------------------------------
// REPL
// ---------------------------------------------------------------------------

static void printHelp(bool loggedIn) {
    if (!loggedIn) {
        std::cout << "Commands:\n"
                     "  register            create a new account\n"
                     "  login               log in\n"
                     "  help                show this help\n"
                     "  quit                exit\n";
    } else {
        std::cout << "Commands:\n"
                     "  add <title>         add a todo\n"
                     "  list                show your todos\n"
                     "  done <id>           mark a todo as done\n"
                     "  undone <id>         mark a todo as not done\n"
                     "  remove <id>         delete a todo\n"
                     "  clear               delete all your todos\n"
                     "  whoami              show current user\n"
                     "  logout              log out\n"
                     "  deleteaccount       delete your account and data\n"
                     "  help                show this help\n"
                     "  quit                exit\n";
    }
}

int main(int argc, char** argv) {
    std::string host = "127.0.0.1";
    int port = 6379;
    if (argc >= 2) host = argv[1];
    if (argc >= 3) port = std::atoi(argv[2]);

    try {
        // Client takes a non-const char*, so hand it a mutable buffer.
        std::vector<char> hostBuf(host.begin(), host.end());
        hostBuf.push_back('\0');
        Client client(hostBuf.data(), port);

        std::cout << "Todo CLI connected to " << host << ":" << port << "\n";
        printHelp(false);

        std::optional<std::string> currentUser;

        while (true) {
            std::string line =
                prompt(currentUser ? "todo(" + *currentUser + ")> " : "todo> ");
            if (!std::cin) {  // EOF (Ctrl-D)
                std::cout << "\n";
                break;
            }
            line = trim(line);
            if (line.empty()) continue;

            std::string cmd = line, arg;
            if (size_t sp = line.find(' '); sp != std::string::npos) {
                cmd = line.substr(0, sp);
                arg = trim(line.substr(sp + 1));
            }
            std::transform(cmd.begin(), cmd.end(), cmd.begin(),
                           [](unsigned char c) { return std::tolower(c); });

            if (cmd == "quit" || cmd == "exit") break;
            if (cmd == "help") { printHelp(currentUser.has_value()); continue; }

            if (!currentUser) {
                if (cmd == "register") {
                    std::string u = prompt("Username: ");
                    std::string p = promptPassword("Password: ");
                    std::string p2 = promptPassword("Confirm password: ");
                    if (p != p2) {
                        std::cout << "Passwords do not match.\n";
                    } else if (registerUser(client, u, p)) {
                        std::cout << "Account created. You can now 'login'.\n";
                    }
                } else if (cmd == "login") {
                    std::string u = prompt("Username: ");
                    std::string p = promptPassword("Password: ");
                    if (verifyLogin(client, u, p)) {
                        currentUser = u;
                        std::cout << "Welcome, " << u << "!\n";
                    } else {
                        std::cout << "Invalid username or password.\n";
                    }
                } else {
                    std::cout << "Please 'login' or 'register' first (type 'help').\n";
                }
                continue;
            }

            // Logged-in commands
            const std::string& user = *currentUser;
            if (cmd == "add") cmdAdd(client, user, arg);
            else if (cmd == "list" || cmd == "ls") cmdList(client, user);
            else if (cmd == "done") cmdSetDone(client, user, arg, true);
            else if (cmd == "undone") cmdSetDone(client, user, arg, false);
            else if (cmd == "remove" || cmd == "rm") cmdRemove(client, user, arg);
            else if (cmd == "clear") cmdClear(client, user);
            else if (cmd == "whoami") std::cout << user << "\n";
            else if (cmd == "logout") {
                std::cout << "Goodbye, " << user << ".\n";
                currentUser.reset();
            } else if (cmd == "deleteaccount") {
                if (cmdDeleteAccount(client, user)) currentUser.reset();
            } else {
                std::cout << "Unknown command '" << cmd << "'. Type 'help'.\n";
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }

    return 0;
}
