#pragma once

#include <boost/filesystem/path.hpp>

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r::Biz::PrintHost::ThreeDPrinterOS {

/// Address of the 3DPrinterOS cloud, used when the user leaves the host field empty.
std::string default_host();

/// Session obtained by logging in through the browser. Shared by all 3DPrinterOS printers.
struct Session
{
    std::string session;
    std::string email;
};

/// Reads the stored session, std::nullopt when the user is not logged in.
std::optional<Session> load_session();
bool save_session(const Session& session);
void clear_session();

/// Item of a cloud list (project, printer type).
struct CloudItem
{
    std::string id;
    std::string name;
};

/// Keys of PrintHostJobData::request_body_json understood by PrintHost3DPrinterOS.
constexpr const char* OPTION_PROJECT_ID      = "project_id";
constexpr const char* OPTION_PRINTER_TYPE_ID = "printer_type_id";
/// Name of a project to create for the upload, used when OPTION_PROJECT_ID is empty.
constexpr const char* OPTION_PROJECT_NAME    = "project_name";

/// Strips nozzle / variant suffixes from a printer preset name, so it can be used to look up
/// the matching cloud printer type (e.g. "Original Prusa MK4 0.4 nozzle" -> "Original Prusa MK4").
std::string extract_model_name(const std::string& preset_name);

/**
 * @brief Synchronous client of the 3DPrinterOS cloud API (apiglobal).
 *
 * Every call blocks, so it has to be run from a job. Failures are reported through the `error`
 * output argument; `cancelled` (optional) is polled while waiting for the server.
 */
class Client
{
public:
    using CancelFn = std::function<bool()>;

    Client(std::string host, std::string ca_file, CancelFn cancelled = nullptr);

    std::string make_url(const std::string& path) const;

    bool check_session(const std::string& session, std::string& error) const;

    /// Token the user confirms in the browser, see login_url().
    std::optional<std::string> generate_login_token(std::string& error) const;
    std::string login_url(const std::string& token) const;
    /// Waits until the user confirms the login in the browser.
    std::optional<Session> wait_for_login(const std::string& token, std::string& error) const;

    std::optional<std::vector<CloudItem>> get_projects(const std::string& session, std::string& error) const;
    /// @param model_name Filters the printer types by description, empty returns all of them.
    std::optional<std::vector<CloudItem>> get_printer_types(
        const std::string& session,
        const std::string& model_name,
        std::string& error
    ) const;

    using ProgressFn = std::function<void(size_t /* uploaded */, size_t /* total */, bool& /* cancel */)>;

    /// @param project_id Existing project to add the file to.
    /// @param new_project_name Project created by the upload, used only when project_id is empty.
    /// @return Cloud file id of the uploaded file.
    std::optional<std::string> upload(
        const std::string& session,
        const boost::filesystem::path& source_path,
        const std::string& filename,
        const std::string& project_id,
        const std::string& new_project_name,
        ProgressFn progress_fn,
        std::string& error
    ) const;

    /// Assigns printer type to the uploaded file. Failure is not fatal for the upload.
    bool update_file(
        const std::string& session,
        const std::string& file_id,
        const std::string& printer_type_id,
        std::string& error
    ) const;

private:
    std::string m_host;
    std::string m_ca_file;
    CancelFn m_cancelled;
};

} // namespace Slic3r::Biz::PrintHost::ThreeDPrinterOS
