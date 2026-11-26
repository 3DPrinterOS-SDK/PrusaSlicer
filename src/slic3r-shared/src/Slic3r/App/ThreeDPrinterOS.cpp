#include "Slic3r/App/ThreeDPrinterOS.hpp"

#include "Slic3r/App/AppServices.hpp"
#include "Slic3r/App/IDialogManager.hpp"
#include "Slic3r/App/OpenBrowser.hpp"
#include "Slic3r/App/PopNotification/PopNotificationCenter.hpp"
#include "Slic3r/Biz/I18N/I18N.hpp"
#include "Slic3r/Biz/Platform/JobManager/JobManager.hpp"
#include "Slic3r/Biz/Platform/PlatformServices.hpp"
#include "Slic3r/Biz/PrintHost/PrintHostJob.hpp"
#include "Slic3r/Biz/PrintHost/ThreeDPrinterOSClient.hpp"
#include "Slic3r/Biz/ProjectInteractor.hpp"
#include "Slic3r/Log.hpp"

#include <boost/algorithm/string/trim.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <optional>
#include <variant>
#include <vector>

namespace Slic3r::App::ThreeDPrinterOS {

namespace Api = Biz::PrintHost::ThreeDPrinterOS;
using Biz::_u8L;
using Biz::Platform::PlatformServices;
using namespace std::chrono_literals;

namespace {

std::atomic<size_t> s_job_counter{0};

std::string ca_file_of(const Biz::PhysicalPrinter::PhysicalPrinterConfig& printer)
{
    if (const auto* up = std::get_if<Biz::PhysicalPrinter::PrinterUpload>(&printer.payload)) {
        return up->ca_file;
    }
    return {};
}

void show_error(Biz::ProjectInteractor& project_interactor, const std::string& header, const std::string& text)
{
    AppServices::instance().pop_notification_center().upsert_notification(
        {PopNotification::PopNotificationType::Custom,
         PopNotification::PopNotificationLevel::Error,
         0s,
         PopNotification::PopNotificationLayoutHeaderText(header, text),
         {},
         project_interactor.selected_project_id()},
        [](const PopNotification::PopNotificationPayload&, const PopNotification::PopNotificationPayload&)
        { return false; }
    );
}

/// Dialog labels must be unique to map the choice back, append the id to duplicates.
std::vector<std::string> unique_labels(const std::vector<Api::CloudItem>& items)
{
    std::vector<std::string> labels;
    labels.reserve(items.size());
    for (const Api::CloudItem& item : items) {
        std::string label = item.name.empty() ? item.id : item.name;
        if (std::find(labels.begin(), labels.end(), label) != labels.end()) {
            label += " (" + item.id + ")";
        }
        labels.push_back(std::move(label));
    }
    return labels;
}

/// Job arguments; JobManager supports only a single custom argument.
struct JobArgs
{
    std::string host;
    std::string ca_file;
    std::string model_name;
};

struct UploadChoices
{
    std::string error;
    std::vector<Api::CloudItem> projects;
    /// Printer types matching the printer model first, then the rest.
    std::vector<Api::CloudItem> printer_types;
};

UploadChoices fetch_upload_choices(Biz::JThread::StopToken stop_token, JobArgs args)
{
    UploadChoices result;
    const std::string& model_name = args.model_name;
    Api::Client client(args.host, args.ca_file, [stop_token] { return stop_token.stop_requested(); });

    const std::optional<Api::Session> session = Api::load_session();
    if (!session) {
        // TRN Error shown when uploading to 3DPrinterOS without being logged in.
        result.error = _u8L("Not logged in to 3DPrinterOS. Log in from the physical printer settings.");
        return result;
    }
    if (!client.check_session(session->session, result.error)) {
        return result;
    }

    std::optional<std::vector<Api::CloudItem>> projects = client.get_projects(session->session, result.error);
    if (!projects) {
        return result;
    }
    result.projects = std::move(*projects);

    std::optional<std::vector<Api::CloudItem>> matching;
    if (!model_name.empty()) {
        matching = client.get_printer_types(session->session, model_name, result.error);
        if (!matching) {
            return result;
        }
        result.printer_types = std::move(*matching);
    }
    std::optional<std::vector<Api::CloudItem>> all = client.get_printer_types(session->session, {}, result.error);
    if (!all) {
        return result;
    }
    for (Api::CloudItem& item : *all) {
        const bool listed = std::any_of(
            result.printer_types.begin(),
            result.printer_types.end(),
            [&item](const Api::CloudItem& other) { return other.id == item.id; }
        );
        if (!listed) {
            result.printer_types.push_back(std::move(item));
        }
    }
    result.error.clear();
    return result;
}

void ask_upload_options(
    Biz::ProjectInteractor& project_interactor,
    const UploadChoices& choices,
    const std::function<void(std::string)>& on_chosen
)
{
    IDialogManager& dialogs = AppServices::instance().dialog_manager();
    nlohmann::json options = nlohmann::json::object();

    if (choices.printer_types.empty()) {
        show_error(
            project_interactor,
            _u8L("Upload to 3DPrinterOS failed"),
            _u8L("No printer types are available in your 3DPrinterOS account.")
        );
        return;
    }
    const std::vector<std::string> type_labels = unique_labels(choices.printer_types);
    const std::string type_label = dialogs.show_combo_dialog(
        // TRN Title of the dialog choosing the 3DPrinterOS printer type for an upload.
        _u8L("3DPrinterOS printer type"),
        _u8L("Printer type of the uploaded G-code:"),
        type_labels
    );
    if (type_label.empty()) {
        return; // canceled
    }
    const auto type_it = std::find(type_labels.begin(), type_labels.end(), type_label);
    options[Api::OPTION_PRINTER_TYPE_ID] =
        choices.printer_types[std::distance(type_labels.begin(), type_it)].id;

    // TRN Option of the 3DPrinterOS project dialog: upload without assigning a project.
    const std::string no_project = _u8L("No project (single file)");
    // TRN Option of the 3DPrinterOS project dialog: create a new project for the upload.
    const std::string new_project = _u8L("New project...");
    constexpr std::ptrdiff_t FIXED_ENTRIES = 2;
    std::vector<std::string> project_labels = unique_labels(choices.projects);
    project_labels.insert(project_labels.begin(), {no_project, new_project});

    // Repeats when the user backs out of naming a new project.
    for (;;) {
        const std::string project_label = dialogs.show_combo_dialog(
            // TRN Title of the dialog choosing the 3DPrinterOS project for an upload.
            _u8L("3DPrinterOS project"),
            _u8L("Add the uploaded file to project:"),
            project_labels
        );
        if (project_label.empty()) {
            return; // canceled
        }
        if (project_label == no_project) {
            break;
        }
        if (project_label != new_project) {
            const auto project_it = std::find(project_labels.begin(), project_labels.end(), project_label);
            options[Api::OPTION_PROJECT_ID] =
                choices.projects[std::distance(project_labels.begin(), project_it) - FIXED_ENTRIES].id;
            break;
        }

        std::string name = dialogs.show_input_dialog(
            // TRN Title of the dialog naming a new 3DPrinterOS project.
            _u8L("New 3DPrinterOS project"),
            _u8L("Name of the new project:"),
            {}
        );
        boost::algorithm::trim(name);
        if (name.empty()) {
            continue; // canceled or blank, choose again
        }
        // Reuse a project of the same name instead of creating a duplicate.
        const auto existing = std::find_if(
            choices.projects.begin(),
            choices.projects.end(),
            [&name](const Api::CloudItem& project) { return project.name == name; }
        );
        if (existing != choices.projects.end()) {
            options[Api::OPTION_PROJECT_ID] = existing->id;
        } else {
            options[Api::OPTION_PROJECT_NAME] = name;
        }
        break;
    }

    on_chosen(options.dump());
}

} // namespace

std::string start_login(
    const std::string& host,
    const std::string& ca_file,
    std::function<void(LoginResult)> done
)
{
    const std::string job_name = "3dprinteros_login" + std::to_string(++s_job_counter);

    std::function job_func = [](Biz::JThread::StopToken stop_token, JobArgs args) -> LoginResult
    {
        Api::Client client(args.host, args.ca_file, [stop_token] { return stop_token.stop_requested(); });

        std::string error;
        const std::optional<std::string> token = client.generate_login_token(error);
        if (!token) {
            return {false, error};
        }

        PlatformServices::instance().main_thread_dispatcher().dispatch_on_main_thread(
            [url = client.login_url(*token)]
            {
                // The user asked to log in, the flow cannot continue without the page.
                open_browser({.url = url, .skip_confirmation = true});
            }
        );

        const std::optional<Api::Session> session = client.wait_for_login(*token, error);
        if (!session) {
            return {false, error};
        }
        if (!Api::save_session(*session)) {
            return {false, _u8L("Could not store the 3DPrinterOS session.")};
        }
        return {true, session->email};
    };

    PlatformServices::instance()
        .job_manager()
        .create_job(job_name, std::move(job_func), JobArgs{host, ca_file, {}})
        .on_result([done](LoginResult result) { done(std::move(result)); })
        .on_exception(
            [done](const std::exception_ptr&)
            { done({false, _u8L("Login to 3DPrinterOS failed.")}); }
        )
        .start();

    return job_name;
}

void cancel_login(const std::string& job_name)
{
    if (!job_name.empty() && PlatformServices::instance().has_job_manager()) {
        PlatformServices::instance().job_manager().request_job_stop(job_name);
    }
}

std::string logged_in_account()
{
    const std::optional<Api::Session> session = Api::load_session();
    if (!session) {
        return {};
    }
    // The e-mail may be missing in old session files, still logged in though.
    return session->email.empty() ? std::string("3DPrinterOS") : session->email;
}

void log_out()
{
    Api::clear_session();
}

void choose_upload_options(
    Biz::ProjectInteractor& project_interactor,
    const Biz::PhysicalPrinter::PhysicalPrinterConfig& printer,
    std::function<void(std::string options_json)> on_chosen
)
{
    const std::string preset_name = printer.hw_config.has_value()
        ? printer.hw_config->name
        : project_interactor.preset_interactor().selected_printer_preset().hw_config.name;
    const std::string model_name = Api::extract_model_name(preset_name);

    std::function job_func = fetch_upload_choices;

    PlatformServices::instance()
        .job_manager()
        .create_job(
            "3dprinteros_upload_options" + std::to_string(++s_job_counter),
            std::move(job_func),
            JobArgs{printer.host, ca_file_of(printer), model_name}
        )
        .on_result(
            [pi_raw = &project_interactor, on_chosen](UploadChoices choices)
            {
                if (!choices.error.empty()) {
                    show_error(*pi_raw, _u8L("Upload to 3DPrinterOS failed"), choices.error);
                    return;
                }
                ask_upload_options(*pi_raw, choices, on_chosen);
            }
        )
        .on_exception(
            [pi_raw = &project_interactor](const std::exception_ptr&)
            {
                show_error(
                    *pi_raw,
                    _u8L("Upload to 3DPrinterOS failed"),
                    _u8L("Could not load projects and printer types from 3DPrinterOS.")
                );
            }
        )
        .start();
}

void OpenUrlListener::on_job_manager_status_changed(
    const Biz::Platform::JobManager::JobManagerStatus& status
)
{
    for (const auto& [job_name, progress] : status) {
        if (!job_name.starts_with("printhost")) {
            continue;
        }
        const auto* payload =
            std::any_cast<Biz::PrintHost::PrintHostJobProgressPayload>(&progress.progress_detail.payload);
        if (payload == nullptr || payload->tag != Biz::PrintHost::PrintHostJobInfoTag::OpenUrl
            || (Biz::PrintHost::PrintHostJobProgressState) progress.progress_detail.info
                != Biz::PrintHost::PrintHostJobProgressState::Info)
        {
            continue;
        }
        // The same status may be reported more than once, open each page once.
        if (!m_opened.emplace(payload->id, payload->message).second) {
            continue;
        }
        open_browser({.url = payload->message, .skip_confirmation = true});
    }
}

} // namespace Slic3r::App::ThreeDPrinterOS
