// UMD seat watcher: polls Testudo's Schedule of Classes and alerts through ntfy
// (push + email) when a watched section opens up or runs low.
//
//   watcher          run until Ctrl+C
//   watcher --test   send one test alert and exit
//
// Reads courses.txt and config.txt from the current directory.
#define NOMINMAX
#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

using std::string;

struct Config {
    string term, topic, email, token;
    string site = "https://app.testudo.umd.edu/soc";
    string ntfy = "https://ntfy.sh";
    int interval = 3;  // seconds between checks
};

struct Section { int open = 0, total = 0, waitlist = 0; };
struct Watch {
    string id;       // "CMSC320-0201", or "CMSC320" for every section
    int limit = -1;  // -1: alert when a seat opens; else alert when open seats <= limit
    bool alerted = false, missing = false;
    ULONGLONG lastAttempt = 0;
};
using Seats = std::map<string, Section>;  // "CMSC320-0201" -> seats

static void log(const string& msg) {
    time_t t = time(nullptr);
    tm lt;
    localtime_s(&lt, &t);
    char ts[32];
    strftime(ts, sizeof ts, "%m-%d %H:%M:%S", &lt);
    printf("[%s] %s\n", ts, msg.c_str());
    fflush(stdout);
}

static string trim(const string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    return a == string::npos ? "" : s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

// Non-empty lines of a file, without comments or a UTF-8 BOM.
static std::vector<string> readLines(const char* path) {
    std::vector<string> out;
    std::ifstream f(path);
    for (string line; std::getline(f, line);) {
        if (line.rfind("\xEF\xBB\xBF", 0) == 0) line.erase(0, 3);
        line = trim(line.substr(0, line.find('#')));
        if (!line.empty()) out.push_back(line);
    }
    return out;
}

static bool loadConfig(Config& c) {
    for (const string& line : readLines("config.txt")) {
        size_t eq = line.find('=');
        if (eq == string::npos) continue;
        string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
        if (k == "term") c.term = v;
        else if (k == "ntfy_topic") c.topic = v;
        else if (k == "ntfy_token") c.token = v;
        else if (k == "email") c.email = v;
        else if (k == "interval_seconds") c.interval = std::max(1, atoi(v.c_str()));
        else if (k == "site") c.site = v;
        else if (k == "ntfy_server") c.ntfy = v;
        else log("config.txt: unknown setting '" + k + "'");
    }
    if (!c.term.empty() && !c.topic.empty()) return true;
    log("config.txt must set term and ntfy_topic (copy config.example.txt)");
    return false;
}

// One rule per line, keyed by its normalized text:
//   CMSC320-0201         alert when a seat opens ("CMSC320" = any section)
//   CMSC320-0101 <= 10   alert when at most 10 seats remain
static std::map<string, Watch> loadCourses(const std::map<string, Watch>& old) {
    std::map<string, Watch> out;
    for (const string& line : readLines("courses.txt")) {
        size_t le = line.find("<=");
        Watch w;
        for (unsigned char ch : line.substr(0, le))
            if (isalnum(ch)) w.id += (char)toupper(ch);
        size_t len = w.id.size();
        bool ok = len == 7 || len == 8 || len == 11 || len == 12;
        if (le != string::npos) {
            string num = trim(line.substr(le + 2));
            ok = ok && !num.empty() && num.size() <= 4 &&
                 num.find_first_not_of("0123456789") == string::npos;
            w.limit = atoi(num.c_str());
        }
        if (!ok) {
            log("courses.txt: ignoring '" + line + "' (expected CMSC320-0201 or CMSC320-0101 <= 10)");
            continue;
        }
        if (len > 8) w.id.insert(len - 4, "-");
        string key = w.limit < 0 ? w.id : w.id + " <= " + std::to_string(w.limit);
        auto it = old.find(key);
        if (it == old.end()) log("Watching " + key);
        out[key] = it == old.end() ? w : it->second;
    }
    return out;
}

static std::wstring widen(const string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

// WinHTTP session; connections are kept alive between polls.
class Http {
    HINTERNET session_;
    std::map<std::wstring, HINTERNET> hosts_;

public:
    Http() {
        session_ = WinHttpOpen(L"umd-seat-watcher/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                               nullptr, nullptr, 0);
        WinHttpSetTimeouts(session_, 5000, 5000, 5000, 10000);
        DWORD gz = WINHTTP_DECOMPRESSION_FLAG_ALL;
        WinHttpSetOption(session_, WINHTTP_OPTION_DECOMPRESSION, &gz, sizeof gz);
    }

    // Returns the HTTP status, or 0 on a network error or incomplete response.
    int request(const wchar_t* method, const string& url, const string& headers,
                const string& body, string& out) {
        out.clear();
        std::wstring u = widen(url), h = widen(headers);
        URL_COMPONENTS p{sizeof p};
        p.dwHostNameLength = p.dwUrlPathLength = p.dwExtraInfoLength = (DWORD)-1;
        if (!WinHttpCrackUrl(u.c_str(), 0, 0, &p)) return 0;
        std::wstring host(p.lpszHostName, p.dwHostNameLength);
        HINTERNET& conn = hosts_[host + L":" + std::to_wstring(p.nPort)];
        if (!conn) conn = WinHttpConnect(session_, host.c_str(), p.nPort, 0);
        HINTERNET r = WinHttpOpenRequest(conn, method, p.lpszUrlPath, nullptr, nullptr, nullptr,
            WINHTTP_FLAG_REFRESH | (p.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0));
        if (!r) return 0;
        DWORD status = 0, sz = sizeof status;
        bool ok = WinHttpSendRequest(r, h.empty() ? nullptr : h.c_str(), (DWORD)-1 * !h.empty(),
                                     (void*)body.data(), (DWORD)body.size(), (DWORD)body.size(), 0) &&
                  WinHttpReceiveResponse(r, nullptr) &&
                  WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                      nullptr, &status, &sz, nullptr);
        char buf[16384];
        for (DWORD n = 0; ok;) {
            ok = WinHttpReadData(r, buf, sizeof buf, &n);
            if (!ok || !n) break;
            out.append(buf, n);
        }
        WinHttpCloseHandle(r);
        return ok ? (int)status : 0;
    }
};

// Text of the first `<span class="cls">` inside [from, to), or "".
static string spanText(const string& h, const char* cls, size_t from, size_t to) {
    string tag = string("class=\"") + cls + "\">";
    size_t a = h.find(tag, from);
    if (a >= to) return "";
    a += tag.size();
    return trim(h.substr(a, h.find('<', a) - a));
}

static Seats parse(const string& h) {
    static const string SEC = "class=\"section-id\">", COURSE = "class=\"course-sections\"";
    Seats out;
    for (size_t c = h.find(COURSE); c != string::npos;) {
        size_t next = h.find(COURSE, c + 1), end = std::min(next, h.size());
        size_t q = h.rfind("id=\"", c);
        if (q != string::npos) {
            string course = h.substr(q + 4, h.find('"', q + 4) - q - 4);
            for (size_t s = h.find(SEC, c); s < end;) {
                size_t sNext = std::min(h.find(SEC, s + 1), end);
                string open = spanText(h, "open-seats-count", s, sNext);
                if (!open.empty())
                    out[course + "-" + spanText(h, "section-id", s, sNext)] = {
                        atoi(open.c_str()),
                        atoi(spanText(h, "total-seats-count", s, sNext).c_str()),
                        atoi(spanText(h, "waitlist-count", s, sNext).c_str())};
                s = sNext;
            }
        }
        c = next;
    }
    return out;
}

// Push first and foremost: if ntfy refuses the email part, resend as push only.
static bool notify(Http& http, const Config& c, const string& title, const string& body) {
    string url = c.ntfy + "/" + c.topic, resp;
    string headers = "Title: " + title +
                     "\r\nPriority: urgent\r\nTags: rotating_light"
                     "\r\nClick: https://app.testudo.umd.edu/#/main/dropAdd";
    if (!c.email.empty() && !c.token.empty()) {
        int st = http.request(L"POST", url,
            headers + "\r\nEmail: " + c.email + "\r\nAuthorization: Bearer " + c.token, body, resp);
        if (st == 200) { log("Sent push + email: " + title); return true; }
        log("Email not accepted (HTTP " + std::to_string(st) + " " + trim(resp) + "), sending push only");
    }
    int st = http.request(L"POST", url, headers, body, resp);
    log(st == 200 ? "Sent push: " + title
                  : "PUSH FAILED (HTTP " + std::to_string(st) + " " + trim(resp) + ")");
    return st == 200;
}

static string describe(const string& id, const Section& s) {
    return id + ": " + std::to_string(s.open) + " of " + std::to_string(s.total) +
           " seats open, waitlist " + std::to_string(s.waitlist);
}

static void check(Http& http, const Config& c, Watch& w, const Seats& seats) {
    const string& id = w.id;
    const bool low = w.limit >= 0;
    string detail;
    int open = 0;
    bool found = false;
    // A bare course matches all its sections; otherwise exactly one.
    for (auto& [key, s] : seats) {
        if (key != id && key.rfind(id + "-", 0) != 0) continue;
        found = true;
        open += std::max(0, s.open);
        if (s.open > 0 || low) detail += (detail.empty() ? "" : "\n") + describe(key, s);
    }
    if (found == w.missing) {
        w.missing = !found;
        log(found ? id + " is listed again"
                  : "WARNING: " + id + " not found in term " + c.term + " (check courses.txt / term)");
    }
    if (!found) return;

    if (w.alerted) {
        // Low-seat rules need a 5 seat margin to re-arm, so hovering around the
        // limit does not use up the daily email quota.
        if (low ? open > w.limit + 5 : open == 0) {
            w.alerted = false;
            log(low ? id + " is back up to " + std::to_string(open) + " open seats"
                    : id + " is full again");
        }
        return;
    }
    if (low ? open > w.limit : open == 0) return;
    if (w.lastAttempt && GetTickCount64() - w.lastAttempt <= 10000) return;
    string title = !low   ? id + " has an open seat!"
                   : open ? id + " is down to " + std::to_string(open) + (open == 1 ? " seat" : " seats")
                          : id + " is full";
    // Only marked alerted once a push succeeds, so failed alerts are retried.
    w.alerted = notify(http, c, title, detail);
    w.lastAttempt = w.alerted ? 0 : GetTickCount64();
}

int main(int argc, char** argv) {
    Config cfg;
    if (!loadConfig(cfg)) return 1;
    Http http;
    if (argc > 1 && string(argv[1]) == "--test")
        return notify(http, cfg, "Seat watcher test", "If you can read this, alerts work.") ? 0 : 1;
    if (!cfg.email.empty() && cfg.token.empty())
        log("NOTE: email is off until ntfy_token is set in config.txt (see README)");

    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);  // no idle sleep while running

    std::map<string, Watch> watches;
    std::filesystem::file_time_type stamp{};
    int backoff = 0;
    for (unsigned long long n = 1;; ++n) {
        ULONGLONG start = GetTickCount64();
        std::error_code ec;
        auto t = std::filesystem::last_write_time("courses.txt", ec);
        if (ec) {
            log("Cannot read courses.txt");
        } else if (t != stamp) {  // edits apply without a restart
            stamp = t;
            watches = loadCourses(watches);
            if (watches.empty()) log("courses.txt is empty");
        }

        if (!watches.empty()) {
            std::set<string> courses;
            for (auto& [key, w] : watches) courses.insert(w.id.substr(0, w.id.find('-')));
            string ids, html;
            for (auto& id : courses) ids += (ids.empty() ? "" : ",") + id;

            int st = http.request(L"GET", cfg.site + "/" + cfg.term + "/sections?courseIds=" + ids,
                                  "", "", html);
            if (st == 200) {
                backoff = 0;
                Seats seats = parse(html);
                for (auto& [key, w] : watches) {
                    check(http, cfg, w, seats);
                    if (n == 1 && seats.count(w.id)) log(describe(w.id, seats[w.id]));
                }
            } else {
                // Ease off if the server complains; retry at normal speed if the network dropped.
                backoff = st ? std::min(60, std::max(cfg.interval, backoff) * 2) : 0;
                log(st ? "Testudo returned HTTP " + std::to_string(st) + ", next try in " +
                             std::to_string(backoff) + "s"
                       : "Could not reach Testudo, retrying");
            }
        }
        ULONGLONG wait = std::max(cfg.interval, backoff) * 1000ULL, used = GetTickCount64() - start;
        if (used < wait) Sleep((DWORD)(wait - used));
    }
}
