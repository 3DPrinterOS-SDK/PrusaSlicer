#include "Slic3r/Biz/PrintHost/PrintHost3DPrinterOS.hpp"

#include "Slic3r/Biz/PrintHost/ThreeDPrinterOSClient.hpp"
#include "Slic3r/Biz/I18N/I18N.hpp"
#include "Slic3r/Log.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <memory>

namespace Slic3r::Biz::PrintHost {

namespace {

/// Bridges the IPrintHost retry callback (which may cancel) to the client's polled cancel check.
ThreeDPrinterOS::Client::CancelFn make_cancel_fn(
    const IPrintHost::RetryFn& retry_fn,
    std::shared_ptr<std::atomic_bool> canceled
)
{
    return [retry_fn, canceled]() -> bool
    {
        if (!*canceled && retry_fn) {
            bool cancel = false;
            retry_fn(Network::IHttp::Retry{0, 0, false}, cancel);
            if (cancel) {
                *canceled = true;
            }
        }
        return *canceled;
    };
}

} // namespace

std::string PrintHost3DPrinterOS::ca_file() const
{
    if (const auto* up = std::get_if<PhysicalPrinter::PrinterUpload>(&m_print_host_config.payload)) {
        return up->ca_file;
    }
    return {};
}

bool PrintHost3DPrinterOS::test(std::string& msg, ProgressFn progress_fn, RetryFn retry_fn) const
{
    auto canceled = std::make_shared<std::atomic_bool>(false);
    ThreeDPrinterOS::Client client(get_host(), ca_file(), make_cancel_fn(retry_fn, canceled));

    const std::optional<ThreeDPrinterOS::Session> session = ThreeDPrinterOS::load_session();
    if (!session) {
        // TRN Error of the 3DPrinterOS connection test.
        msg = _u8L("Not logged in to 3DPrinterOS. Use the Log In button first.");
        return false;
    }
    if (!client.check_session(session->session, msg)) {
        // TRN Error of the 3DPrinterOS connection test. {} is the server message.
        msg = fmt::format(fmt::runtime(_u8L("3DPrinterOS session is not valid, please log in again: {}")), msg);
        return false;
    }
    return true;
}

bool PrintHost3DPrinterOS::perform(ProgressFn progress_fn, RetryFn retry_fn, ErrorFn error_fn, InfoFn info_fn) const
{
    auto canceled = std::make_shared<std::atomic_bool>(false);
    ThreeDPrinterOS::Client client(get_host(), ca_file(), make_cancel_fn(retry_fn, canceled));

    const std::optional<ThreeDPrinterOS::Session> session = ThreeDPrinterOS::load_session();
    if (!session) {
        error_fn(_u8L("Not logged in to 3DPrinterOS. Log in from the physical printer settings."));
        return false;
    }

    std::string error;
    if (!client.check_session(session->session, error)) {
        error_fn(fmt::format(fmt::runtime(_u8L("3DPrinterOS session is not valid, please log in again: {}")), error));
        return false;
    }

    std::string project_id;
    std::string project_name;
    std::string printer_type_id;
    if (!m_upload_data.request_body_json.empty()) {
        try {
            const nlohmann::json options = nlohmann::json::parse(m_upload_data.request_body_json);
            project_id      = options.value(ThreeDPrinterOS::OPTION_PROJECT_ID, "");
            project_name    = options.value(ThreeDPrinterOS::OPTION_PROJECT_NAME, "");
            printer_type_id = options.value(ThreeDPrinterOS::OPTION_PRINTER_TYPE_ID, "");
        } catch (const nlohmann::json::exception& e) {
            SPDLOG_ERROR("3DPrinterOS: Invalid upload options `{}`: {}", m_upload_data.request_body_json, e.what());
        }
    }

    const std::string filename = m_upload_data.dest_path.filename().string();
    SPDLOG_INFO(
        "3DPrinterOS: Uploading file {} (project: `{}`, new project: `{}`, printer type: `{}`, print: {})",
        filename,
        project_id,
        project_name,
        printer_type_id,
        m_upload_data.post_action == PrintHostAfterUploadAction::StartPrint
    );

    const std::optional<std::string> file_id = client.upload(
        session->session,
        m_upload_data.source_path,
        filename,
        project_id,
        project_name,
        [&progress_fn, canceled](size_t ulnow, size_t ultotal, bool& cancel)
        {
            static const std::string empty;
            progress_fn(Network::IHttp::Progress(0, 0, ultotal, ulnow, empty), cancel);
            if (cancel) {
                *canceled = true;
            }
        },
        error
    );
    if (!file_id) {
        if (!*canceled) {
            error_fn(std::move(error));
        }
        return false;
    }

    // Assigning the printer type only makes the file printable without asking in the cloud UI,
    // so a failure does not fail the upload.
    if (!client.update_file(session->session, *file_id, printer_type_id, error)) {
        SPDLOG_WARN("3DPrinterOS: Failed to update uploaded file {}: {}", *file_id, error);
    }

    if (m_upload_data.post_action == PrintHostAfterUploadAction::StartPrint) {
        info_fn(PrintHostJobInfoTag::OpenUrl, client.make_url("quickprint?file_id=" + *file_id));
    }
    return true;
}

} // namespace Slic3r::Biz::PrintHost
