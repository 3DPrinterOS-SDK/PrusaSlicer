#pragma once

#include <Slic3r/Biz/PrintHost/IPrintHost.hpp>

namespace Slic3r::Biz::PrintHost {

/**
 * Uploads to the 3DPrinterOS cloud.
 *
 * Authentication uses the session obtained by browser login (see ThreeDPrinterOSClient), not the
 * fields of the physical printer. The cloud project and printer type chosen by the user are passed
 * in PrintHostJobData::request_body_json (keys ThreeDPrinterOS::OPTION_*).
 */
class PrintHost3DPrinterOS : public IPrintHost
{
public:
    PrintHost3DPrinterOS(PhysicalPrinter::PhysicalPrinterConfig config, PrintHostJobData data) :
        IPrintHost(std::move(config), std::move(data))
    {}

    PrintHost3DPrinterOS(const PrintHost3DPrinterOS&)                = delete;
    PrintHost3DPrinterOS& operator=(const PrintHost3DPrinterOS&)     = delete;
    PrintHost3DPrinterOS(PrintHost3DPrinterOS&& other) noexcept            = default;
    PrintHost3DPrinterOS& operator=(PrintHost3DPrinterOS&& other) noexcept = default;

    ~PrintHost3DPrinterOS() override {}

    bool perform(ProgressFn progress_fn, RetryFn retry_fn, ErrorFn error_fn, InfoFn info_fn) const override;

    const char* get_name() const override { return "3DPrinterOS"; }

    /// Checks the stored login session against the cloud. Does not log in.
    bool test(std::string& msg, ProgressFn progress_fn, RetryFn retry_fn) const override;

private:
    std::string ca_file() const;
};

} // namespace Slic3r::Biz::PrintHost
