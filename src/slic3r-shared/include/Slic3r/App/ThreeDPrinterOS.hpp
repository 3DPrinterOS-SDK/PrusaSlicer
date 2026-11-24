#pragma once

#include "Slic3r/Biz/PhysicalPrinter/PhysicalPrinterConfig.hpp"
#include "Slic3r/Biz/Platform/JobManager/IJobManagerStatusChangedListener.hpp"

#include <functional>
#include <set>
#include <string>

namespace Slic3r::Biz {
class ProjectInteractor;
} // namespace Slic3r::Biz

/// UI flows of the 3DPrinterOS cloud print host (login, upload options, quick print page).
namespace Slic3r::App::ThreeDPrinterOS {

struct LoginResult
{
    bool ok{false};
    /// E-mail of the logged in account on success, error message otherwise.
    std::string message;
};

/**
 * @brief Logs in to 3DPrinterOS: opens the login page in the browser and waits for confirmation.
 *
 * Runs in a job, `done` is called on the main thread unless the login is canceled.
 * @return Name of the job, pass it to cancel_login().
 */
std::string start_login(
    const std::string& host,
    const std::string& ca_file,
    std::function<void(LoginResult)> done
);
void cancel_login(const std::string& job_name);

/// E-mail of the logged in account, empty when not logged in.
std::string logged_in_account();
void log_out();

/**
 * @brief Lets the user pick the cloud project and printer type for an upload.
 *
 * Fetches the lists in a job, then asks with dialogs. `on_chosen` receives the options for
 * PrintHostJobData::request_body_json and is not called when the user cancels or fetching fails
 * (the failure is shown as a notification).
 */
void choose_upload_options(
    Biz::ProjectInteractor& project_interactor,
    const Biz::PhysicalPrinter::PhysicalPrinterConfig& printer,
    std::function<void(std::string options_json)> on_chosen
);

/// Opens pages requested by print host jobs (PrintHostJobInfoTag::OpenUrl).
class OpenUrlListener : public Biz::Platform::JobManager::IJobManagerStatusChangedListener
{
public:
    void on_job_manager_status_changed(
        const Biz::Platform::JobManager::JobManagerStatus& status
    ) override;

private:
    std::set<std::pair<size_t, std::string>> m_opened;
};

} // namespace Slic3r::App::ThreeDPrinterOS
