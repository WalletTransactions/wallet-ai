// Каждый зарегистрированный маршрут обязан быть либо в таблице scope
// (authz::required_scope), либо в списке служебных путей без токена
// (authz::is_service_path) — wallet-api#80. Иначе gate ответит на него 404.
//
// cpp-httplib не отдаёт список маршрутов, поэтому он собирается из исходников:
// вызовы svr.Get/Post/... и svr.set_mount_point. Чего разбор не понял (путь не
// литералом, сервер под другим именем) — провал теста, а не пропуск.
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "access.hpp"
#include "nlohmann/json.hpp"
#include "test_framework.hpp"

namespace {

struct Route {
    std::string method;
    std::string path;
};

struct Scan {
    std::vector<Route> routes;
    std::vector<std::string> problems;
};

std::string strip_line_comments(const std::string& text) {
    std::string out;
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(pos, end - pos);
        std::size_t first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line.compare(first, 2, "//") != 0) out += line;
        out += '\n';
        pos = end + 1;
    }
    return out;
}

void skip_spaces(const std::string& s, std::size_t& i) {
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
}

// Строковый литерал с позиции i: "..." или R"(...)".
bool read_literal(const std::string& s, std::size_t i, std::string& out) {
    skip_spaces(s, i);
    std::string open = "\"", close = "\"";
    if (s.compare(i, 3, "R\"(") == 0) {
        open = "R\"(";
        close = ")\"";
    } else if (s.compare(i, 1, "\"") != 0) {
        return false;
    }
    i += open.size();
    std::size_t end = s.find(close, i);
    if (end == std::string::npos) return false;
    out = s.substr(i, end - i);
    return true;
}

void scan(const std::string& source, const std::string& name, Scan& out) {
    const std::string s = strip_line_comments(source);

    const std::string decl = "httplib::Server&";
    for (std::size_t i = s.find(decl); i != std::string::npos; i = s.find(decl, i + 1)) {
        std::size_t p = i + decl.size();
        skip_spaces(s, p);
        std::string id;
        while (p < s.size() && (std::isalnum(static_cast<unsigned char>(s[p])) || s[p] == '_')) id += s[p++];
        if (!id.empty() && id != "svr") out.problems.push_back(name + ": сервер назван " + id + ", а не svr");
    }

    for (const char* method : {"Get", "Post", "Put", "Patch", "Delete", "Options", "set_mount_point"}) {
        const std::string call = std::string("svr.") + method + "(";
        for (std::size_t i = s.find(call); i != std::string::npos; i = s.find(call, i + 1)) {
            std::string path;
            if (!read_literal(s, i + call.size(), path)) {
                out.problems.push_back(name + ": путь не литералом в " + call);
                continue;
            }
            std::string verb = method;
            if (verb == "set_mount_point") {
                verb = "GET";
                path += "/x";
            }
            for (char& c : verb) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            // "/prefix/" + id — литерал лишь начало пути.
            if (path.size() > 1 && path.back() == '/') path += "x";
            out.routes.push_back({verb, path});
        }
    }
}

bool covered(const Route& r) {
    // Ровно одно из двух: путь и со scope, и служебный — тоже ошибка.
    return authz::required_scope(r.method, r.path).empty() == authz::is_service_path(r.path);
}

} // namespace

TEST(every_registered_route_has_scope_or_is_service_path) {
    Scan found;
    for (const auto& e : std::filesystem::recursive_directory_iterator(SERVICE_SRC_DIR)) {
        const auto ext = e.path().extension();
        if (!e.is_regular_file() || (ext != ".cpp" && ext != ".hpp")) continue;
        std::ifstream in(e.path(), std::ios::binary);
        std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        scan(text, e.path().filename().string(), found);
    }

    for (const auto& p : found.problems) testing::report_failure(p, __FILE__, __LINE__);
    for (const auto& r : found.routes) {
        if (!covered(r)) {
            testing::report_failure("маршрут без scope: " + r.method + " " + r.path +
                                        " — добавьте его в required_scope() (access.cpp)",
                                    __FILE__, __LINE__);
        }
    }

    // Разбор действительно что-то нашёл: и API, и служебные пути.
    std::size_t api = 0, service = 0;
    for (const auto& r : found.routes) ++(authz::is_service_path(r.path) ? service : api);
    CHECK_EQ(service, std::size_t{6}); // openapi, docs, healthz, metrics, version, swagger-ui
    CHECK(api >= std::size_t{20});
}

TEST(route_scan_catches_forgotten_and_unreadable_routes) {
    Scan s;
    scan("// svr.Get(\"/commented\", h);\n"
         "svr.Get(\"/api/forgotten\", h);\n"
         "svr.Post(\n    R\"(/api/raw/([0-9]+))\", h);\n"
         "svr.Put(kPath, h);\n"
         "void reg(httplib::Server& other);\n",
         "sample.cpp", s);
    REQUIRE(s.routes.size() == 2);
    CHECK_EQ(s.routes[0].path, std::string("/api/forgotten"));
    CHECK(!covered(s.routes[0]));
    CHECK_EQ(s.routes[1].method, std::string("POST"));
    CHECK_EQ(s.routes[1].path, std::string("/api/raw/([0-9]+)"));
    CHECK_EQ(s.problems.size(), std::size_t{2});
}

TEST(gate_denies_unknown_path_by_default) {
    jwks::Cache cache("http://127.0.0.1:1"); // до JWKS дело не доходит
    for (const char* path : {"/", "/api/forgotten", "/api/aix", "/healthzx", "/docs/x", "/vendor/swagger-uix"}) {
        httplib::Request req;
        req.method = "GET";
        req.path = path;
        httplib::Response res;
        CHECK(authz::gate(req, res, cache) == httplib::Server::HandlerResponse::Handled);
        CHECK_EQ(res.status, 404);
        CHECK_EQ(nlohmann::json::parse(res.body).value("error", std::string{}), std::string("not_found"));
    }
    for (const char* path : {"/healthz", "/version", "/metrics", "/openapi.yaml", "/docs",
                             "/vendor/swagger-ui/swagger-ui.css"}) {
        httplib::Request req;
        req.method = "GET";
        req.path = path;
        httplib::Response res;
        CHECK(authz::gate(req, res, cache) == httplib::Server::HandlerResponse::Unhandled);
    }
}
