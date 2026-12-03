#pragma once
#include "VideoStream.h"
#include <wx/image.h>
#include <wx/string.h>
#include <vector>
#include <utility>

class WebhookNotifier {
public:
    // Blocking network calls never call from the UI thread.
    static bool SendShinyAlert(const wxImage& frame, const wxString& webhookUrl, const wxString& pingName);
    // Sends the two compared detection boxes and their scores as a separate message
    static bool SendDebugInfo(const ShinyDebugInfo& info, const wxString& webhookUrl);

private:
    // Posts content with each (file name, image) pair attached as a PNG, invalid images are skipped
    static bool PostToWebhook(const wxString& webhookUrl, const wxString& content, const std::vector<std::pair<wxString, wxImage>>& images);
};
