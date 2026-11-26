#include "Slic3r/Biz/PrintHost/ThreeDPrinterOSClient.hpp"

#include "Slic3r/Biz/Network/IHttp.hpp"
#include "Slic3r/Biz/I18N/I18N.hpp"
#include "Slic3r/Directories.hpp"
#include "Slic3r/Log.hpp"
#include "Slic3r/Version.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <regex>
#include <thread>

namespace fs = boost::filesystem;
using Slic3r::Biz::Network::IHttp;

namespace Slic3r::Biz::PrintHost::ThreeDPrinterOS {

namespace {

constexpr const char* SESSION_FILE_NAME = "3dprinteros_api_cred.json";
// Request timeout of a single login poll; the server holds the request until the user confirms.
constexpr long LOGIN_REQUEST_TIMEOUT_S = 60;
constexpr int LOGIN_MAX_ATTEMPTS       = 10;
constexpr auto LOGIN_RETRY_DELAY       = std::chrono::milliseconds(500);
// Value of upload_type_id identifying uploads made by slicer plugins.
constexpr const char* UPLOAD_TYPE_ID = "7";

fs::path session_file_path()
{
    return (fs::path(Slic3r::data_dir()) / SESSION_FILE_NAME).make_preferred();
}

std::string json_to_string(const nlohmann::json& value)
{
    if (value.is_string()) {
        return value.get<std::string>();
    }
    if (value.is_null()) {
        return {};
    }
    return value.dump();
}

/// Error message of a {"result": false, "message": ...} response.
std::string response_error(const nlohmann::json& resp)
{
    if (auto it = resp.find("message"); it != resp.end() && it->is_string()) {
        return it->get<std::string>();
    }
    return _u8L("Unknown error occurred");
}

bool response_ok(const nlohmann::json& resp)
{
    auto it = resp.find("result");
    return it != resp.end() && it->is_boolean() && it->get<bool>();
}

std::string form_value(const std::string& key, const std::string& value)
{
    return key + "=" + IHttp::escape_string(value);
}

} // namespace

std::string default_host()
{
    return "https://cloud.3dprinteros.com";
}

std::optional<Session> load_session()
{
    const fs::path path = session_file_path();
    boost::system::error_code ec;
    if (!fs::exists(path, ec)) {
        return std::nullopt;
    }
    try {
        boost::nowide::ifstream file(path.string());
        nlohmann::json json = nlohmann::json::parse(file);
        Session session{json.value("session", ""), json.value("email", "")};
        if (session.session.empty()) {
            return std::nullopt;
        }
        return session;
    } catch (const std::exception& e) {
        SPDLOG_ERROR("3DPrinterOS: Failed to read session file {}: {}", path.string(), e.what());
    }
    return std::nullopt;
}

bool save_session(const Session& session)
{
    const fs::path path = session_file_path();
    try {
        nlohmann::json json{{"session", session.session}, {"email", session.email}};
        boost::nowide::ofstream file(path.string(), std::ios::trunc);
        file << json.dump(4);
        if (!file) {
            SPDLOG_ERROR("3DPrinterOS: Failed to write session file {}", path.string());
            return false;
        }
    } catch (const std::exception& e) {
        SPDLOG_ERROR("3DPrinterOS: Failed to write session file {}: {}", path.string(), e.what());
        return false;
    }
    return true;
}

void clear_session()
{
    boost::system::error_code ec;
    fs::remove(session_file_path(), ec);
    if (ec) {
        SPDLOG_ERROR("3DPrinterOS: Failed to remove session file: {}", ec.message());
    }
}

std::string extract_model_name(const std::string& input)
{
    static const std::vector<std::regex> prusa_patterns{
        std::regex(R"(Original Prusa i3 MK2)"),
        std::regex(R"(Original Prusa XL)"),
        std::regex(R"(Original Prusa MINI)"),
        std::regex(R"(Original Prusa MK4S)"),
        std::regex(R"(Original Prusa MK4)"),
        std::regex(R"(Prusa CORE One)"),
    };

    std::smatch matches;
    for (const std::regex& pattern : prusa_patterns) {
        if (std::regex_search(input, matches, pattern)) {
            return matches[0];
        }
    }

    static const std::regex nozzle_suffix(
        R"(^(.*?)\s*(?:\(|\||\b)\s*\d+(\.\d+)?\s*mm|\d+(\.\d+)?\s*Nozzle)",
        std::regex::icase
    );
    if (std::regex_search(input, matches, nozzle_suffix) && matches[1].length() > 0) {
        return matches[1];
    }
    return input;
}

Client::Client(std::string host, std::string ca_file, CancelFn cancelled) :
    m_host(host.empty() ? default_host() : std::move(host)),
    m_ca_file(std::move(ca_file)),
    m_cancelled(std::move(cancelled))
{}

std::string Client::make_url(const std::string& path) const
{
    std::string base = m_host;
    if (base.rfind("http://", 0) != 0 && base.rfind("https://", 0) != 0) {
        base = "https://" + base;
    }
    if (base.back() != '/') {
        base += '/';
    }
    return base + path;
}

namespace {

/// POSTs url-encoded form and parses the JSON response. Transport errors are turned into
/// {"result": false, "message": error}, so the callers only deal with the API format.
nlohmann::json send_form(
    const std::string& url,
    std::string body,
    const std::string& ca_file,
    const Client::CancelFn& cancelled,
    long timeout_s = 0
)
{
    nlohmann::json resp;
    auto cancel_check = [&cancelled](bool& cancel)
    {
        if (cancelled && cancelled()) {
            cancel = true;
        }
    };

    std::unique_ptr<IHttp> http = IHttp::create(
        IHttp::RequestMethod::Post,
        url,
        [cancel_check](IHttp::Retry, bool& cancel) { cancel_check(cancel); }
    );
    if (timeout_s > 0) {
        http->timeout_total(timeout_s);
    }
    if (!ca_file.empty()) {
        http->ca_file(ca_file);
    }
    http->header("Content-Type", "application/x-www-form-urlencoded");
    http->set_post_body(std::move(body));
    http->on_complete(
            [&resp](std::string body, unsigned)
            {
                try {
                    resp = nlohmann::json::parse(body);
                } catch (const nlohmann::json::exception&) {
                    SPDLOG_ERROR("3DPrinterOS: Could not parse server response: {}", body);
                    resp = {{"result", false}, {"message", _u8L("Could not parse server response")}};
                }
            }
        )
        .on_error(
            [&resp, &url](std::string body, std::string error, unsigned status)
            {
                SPDLOG_ERROR("3DPrinterOS: Request {} failed: {}, HTTP {}, body: `{}`", url, error, status, body);
                resp = {
                    {"result", false},
                    {"message", status != 0 ? "HTTP " + std::to_string(status) : error}
                };
            }
        )
        .on_progress([cancel_check](IHttp::Progress, bool& cancel) { cancel_check(cancel); })
        .perform_sync();

    if (resp.is_null()) {
        resp = {{"result", false}, {"message", _u8L("Canceled")}};
    }
    return resp;
}

std::optional<std::vector<CloudItem>> parse_items(
    const nlohmann::json& resp,
    const char* name_key,
    std::string& error
)
{
    if (!response_ok(resp)) {
        error = response_error(resp);
        return std::nullopt;
    }
    std::vector<CloudItem> items;
    const auto it = resp.find("message");
    if (it == resp.end() || !it->is_array()) {
        return items;
    }
    for (const nlohmann::json& item : *it) {
        if (!item.is_object()) {
            continue;
        }
        items.push_back({
            json_to_string(item.value("id", nlohmann::json{})),
            json_to_string(item.value(name_key, nlohmann::json{}))
        });
    }
    return items;
}

} // namespace

bool Client::check_session(const std::string& session, std::string& error) const
{
    if (session.empty()) {
        error = _u8L("Not logged in to 3DPrinterOS.");
        return false;
    }
    nlohmann::json resp = send_form(
        make_url("apiglobal/check_session"),
        form_value("session", session),
        m_ca_file,
        m_cancelled
    );
    if (!response_ok(resp)) {
        error = response_error(resp);
        return false;
    }
    return true;
}

std::optional<std::string> Client::generate_login_token(std::string& error) const
{
    nlohmann::json resp = send_form(
        make_url("apiglobal/generate_login_token"),
        "app_type=plugin&" + form_value("app_name", SLIC3R_BUILD_ID),
        m_ca_file,
        m_cancelled
    );
    if (!response_ok(resp)) {
        error = response_error(resp);
        return std::nullopt;
    }
    std::string token = json_to_string(resp.value("message", nlohmann::json{}));
    if (token.empty()) {
        error = _u8L("Could not get a login token from 3DPrinterOS.");
        return std::nullopt;
    }
    return token;
}

std::string Client::login_url(const std::string& token) const
{
    return make_url("noauth/apiglobal_login_with_token/" + token);
}

std::optional<Session> Client::wait_for_login(const std::string& token, std::string& error) const
{
    for (int attempt = 0; attempt < LOGIN_MAX_ATTEMPTS; ++attempt) {
        if (m_cancelled && m_cancelled()) {
            error = _u8L("Canceled");
            return std::nullopt;
        }

        nlohmann::json resp = send_form(
            make_url("apiglobal/login_with_token"),
            form_value("token", token),
            m_ca_file,
            m_cancelled,
            LOGIN_REQUEST_TIMEOUT_S
        );
        if (!response_ok(resp)) {
            error = response_error(resp);
            return std::nullopt;
        }

        const auto msg = resp.find("message");
        if (msg != resp.end() && msg->is_object() && msg->contains("session")) {
            Session session{
                json_to_string((*msg)["session"]),
                json_to_string(msg->value("email", nlohmann::json{}))
            };
            if (!session.session.empty()) {
                return session;
            }
        }
        // Not confirmed in the browser yet.
        std::this_thread::sleep_for(LOGIN_RETRY_DELAY);
    }
    error = _u8L("Login was not confirmed in time.");
    return std::nullopt;
}

std::optional<std::vector<CloudItem>>
Client::get_projects(const std::string& session, std::string& error) const
{
    nlohmann::json resp = send_form(
        make_url("apiglobal/get_projects"),
        form_value("session", session),
        m_ca_file,
        m_cancelled
    );
    return parse_items(resp, "name", error);
}

std::optional<std::vector<CloudItem>> Client::get_printer_types(
    const std::string& session,
    const std::string& model_name,
    std::string& error
) const
{
    std::string body = form_value("session", session);
    if (!model_name.empty()) {
        body += "&" + form_value("description", model_name) + "&"
            + form_value("software_version", SLIC3R_BUILD_ID);
    }
    nlohmann::json resp =
        send_form(make_url("apiglobal/get_printer_types"), std::move(body), m_ca_file, m_cancelled);
    return parse_items(resp, "description", error);
}

std::optional<std::string> Client::upload(
    const std::string& session,
    const fs::path& source_path,
    const std::string& filename,
    const std::string& project_id,
    const std::string& new_project_name,
    ProgressFn progress_fn,
    std::string& error
) const
{
    const std::string url = make_url("apiglobal/upload");
    nlohmann::json resp;
    bool canceled = false;

    std::unique_ptr<IHttp> http = IHttp::create(
        IHttp::RequestMethod::Post,
        url,
        [this](IHttp::Retry, bool& cancel)
        {
            if (m_cancelled && m_cancelled()) {
                cancel = true;
            }
        }
    );
    if (!m_ca_file.empty()) {
        http->ca_file(m_ca_file);
    }
    http->form_add("session", session)
        .form_add("upload_type_id", UPLOAD_TYPE_ID)
        .form_add("upload_soft_name", SLIC3R_BUILD_ID)
        .form_add("zip", "false")
        .form_add_file("file", source_path, filename);
    if (!project_id.empty()) {
        http->form_add("project_id", project_id);
    } else if (!new_project_name.empty()) {
        http->form_add("project_name", new_project_name);
        http->form_add("project_color", "grey");
    }

    http->on_complete(
            [&resp](std::string body, unsigned)
            {
                try {
                    resp = nlohmann::json::parse(body);
                } catch (const nlohmann::json::exception&) {
                    SPDLOG_ERROR("3DPrinterOS: Could not parse upload response: {}", body);
                    resp = {{"result", false}, {"message", _u8L("Could not parse server response")}};
                }
            }
        )
        .on_error(
            [&resp](std::string body, std::string err, unsigned status)
            {
                SPDLOG_ERROR("3DPrinterOS: Error uploading file: {}, HTTP {}, body: `{}`", err, status, body);
                resp = {
                    {"result", false},
                    {"message", status != 0 ? fmt::format("HTTP {}: {}", status, body) : err}
                };
            }
        )
        .on_progress(
            [&](IHttp::Progress progress, bool& cancel)
            {
                if (progress_fn) {
                    progress_fn(progress.ulnow, progress.ultotal, cancel);
                }
                if (m_cancelled && m_cancelled()) {
                    cancel = true;
                }
                canceled = canceled || cancel;
            }
        )
        .perform_sync();

    if (canceled) {
        SPDLOG_INFO("3DPrinterOS: Upload canceled");
        error = _u8L("Canceled");
        return std::nullopt;
    }
    if (!response_ok(resp)) {
        error = resp.is_null() ? _u8L("Error during file upload") : response_error(resp);
        return std::nullopt;
    }
    const auto msg = resp.find("message");
    std::string file_id = msg != resp.end() && msg->is_object()
        ? json_to_string(msg->value("file_id", nlohmann::json{}))
        : std::string{};
    if (file_id.empty()) {
        error = _u8L("Error during file upload");
        return std::nullopt;
    }
    return file_id;
}

bool Client::update_file(
    const std::string& session,
    const std::string& file_id,
    const std::string& printer_type_id,
    std::string& error
) const
{
    const std::string prefix = "updates[" + file_id + "]";
    std::string body = form_value("session", session) + "&" + form_value(prefix + "[ptype]", printer_type_id)
        + "&" + form_value(prefix + "[gtype]", SLIC3R_BUILD_ID) + "&" + form_value(prefix + "[zip]", "false");
    nlohmann::json resp =
        send_form(make_url("apiglobal/file_update"), std::move(body), m_ca_file, m_cancelled);
    if (!response_ok(resp)) {
        error = response_error(resp);
        return false;
    }
    return true;
}

} // namespace Slic3r::Biz::PrintHost::ThreeDPrinterOS
