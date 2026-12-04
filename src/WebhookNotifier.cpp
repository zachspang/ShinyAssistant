#include "WebhookNotifier.h"
#include "Logging.h"
#include <wx/mstream.h>
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <string>

bool WebhookNotifier::SendShinyAlert(const wxImage& frame, const wxString& webhookUrl, const wxString& pingName) {
    if (!frame.IsOk()) {
        Log("Cannot send shiny alert: invalid frame");
        return false;
    }

    //Format payload content
    wxString content = pingName.IsEmpty()
    ? wxString("Shiny detected!")
    : wxString::Format("<@%s> Shiny detected!", pingName);

    return PostToWebhook(webhookUrl, content, {{"shiny.png", frame}});
}

bool WebhookNotifier::SendDebugInfo(const ShinyDebugInfo& info, const wxString& webhookUrl) {
    wxString content = wxString::Format("Debug info\nSimilarity between the two images: %.3f\nAverage similarity: %.3f",
        info.similarity, info.avgSimilarity);

    return PostToWebhook(webhookUrl, content, {{"previous_check.png", info.previousCheck}, {"current_check.png", info.currentCheck}});
}

bool WebhookNotifier::PostToWebhook(const wxString& webhookUrl, const wxString& content, const std::vector<std::pair<wxString, wxImage>>& images) {
    if (webhookUrl.IsEmpty()) {
        Log("Webhook URL not set, skipping shiny alert");
        return false;
    }

    nlohmann::json payload;
    payload["content"] = content.ToUTF8().data();

    wxString jsonPayload = wxString::FromUTF8(payload.dump());

    CURL* curl = curl_easy_init();
    if (!curl) {
        Log("curl_easy_init failed");
        return false;
    }

    curl_mime* mime = curl_mime_init(curl);

    curl_mimepart* jsonPart = curl_mime_addpart(mime);
    curl_mime_name(jsonPart, "payload_json");
    curl_mime_type(jsonPart, "application/json");
    wxScopedCharBuffer jsonUtf8 = jsonPayload.ToUTF8();
    curl_mime_data(jsonPart, jsonUtf8.data(), jsonUtf8.length());

    //Attach each image as a PNG, curl_mime_data copies the data
    int fileCount = 0;
    for (const auto& [fileName, image] : images) {
        if (!image.IsOk()) {
            Log(wxString::Format("Skipping invalid image %s in webhook message", fileName));
            continue;
        }
        wxMemoryOutputStream pngStream;
        image.SaveFile(pngStream, wxBITMAP_TYPE_PNG);
        wxStreamBuffer* buf = pngStream.GetOutputStreamBuffer();

        curl_mimepart* filePart = curl_mime_addpart(mime);
        curl_mime_name(filePart, wxString::Format("files[%d]", fileCount++).ToUTF8().data());
        curl_mime_filename(filePart, fileName.ToUTF8().data());
        curl_mime_type(filePart, "image/png");
        curl_mime_data(filePart, (const char*)buf->GetBufferStart(), buf->GetBufferSize());
    }

    wxScopedCharBuffer urlUtf8 = webhookUrl.ToUTF8();
    curl_easy_setopt(curl, CURLOPT_URL, urlUtf8.data());
    curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);

    // Keep Discord's reply in memory, by default curl writes it to stdout which doesn't exist in a GUI app
    std::string response;
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, +[](char* data, size_t size, size_t count, void* userData) {
        static_cast<std::string*>(userData)->append(data, size * count);
        return size * count;
    });
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);

    CURLcode res = curl_easy_perform(curl);
    bool success = false;

    if (res == CURLE_OK) {
        long statusCode = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &statusCode);
        success = (statusCode >= 200 && statusCode < 300);
        Log(wxString::Format("Discord webhook response: %ld", statusCode));
        if (!success) {
            Log(wxString::Format("Discord webhook error: %s", wxString::FromUTF8(response)));
        }
    } else {
        Log(wxString::Format("Webhook send failed: %s", curl_easy_strerror(res)));
    }

    curl_mime_free(mime);
    curl_easy_cleanup(curl);

    return success;
}