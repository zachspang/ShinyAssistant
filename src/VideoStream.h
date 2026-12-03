#pragma once
#include <wx/image.h>
#include <opencv2/opencv.hpp>
#include <mutex>
#include <atomic>
#include <thread>
#include <map>

// What the last shiny detection compared, for debugging false positives
struct ShinyDebugInfo {
    wxImage previousCheck; // Detection box from this check's previous run
    wxImage currentCheck;  // Detection box that was detected as shiny
    double similarity = 0;
    double avgSimilarity = 0; // Average similarity of this check's earlier runs
};

class VideoStream
{
public: 
    VideoStream();
    ~VideoStream();

    void StartCapture(int deviceIndex = 0); // Starts video capture
    void StopCapture(); // Joins m_captureThread if running
    void SwitchCamera(int deviceIndex); // Stops current capture, starts a new one on deviceIndex
    int GetWebcamCount(); // Counts number of webcams user has connected. Returns a default value of 2 with debugger attached
    wxImage GetWxImageFromFrame(); // Convert frame to wxImage
    ShinyDebugInfo GetShinyDebugInfo(); // Only valid after CheckShiny returned true
    // Compares the current detection to the last detection made by the same check (checkId), if it is very different assume it is a shiny.
    // Each checkId keeps its own baseline so a macro can check several different pokemon per loop (ex. HGSS starters)
    bool CheckShiny(const std::atomic<bool>& keepRunning, size_t checkId = 0);
    bool CheckChange(); // If change detection loop is running this returns true if a change has been detected, otherwise it starts the change detection
    bool IsCheckingChange() const { return m_checkingChange; }
    void StopCheckingChange();
    void ResetDetectionFrame();
    std::atomic<int> m_rectX = 78;
    std::atomic<int> m_rectY = 365;
    std::atomic<int> m_rectW = 293;
    std::atomic<int> m_rectH = 51;
private:
    std::thread m_captureThread;
    std::atomic<bool> m_stopCapture{false};

    cv::Mat m_frame;
    std::mutex m_frameMutex;

    // Per shiny check state, keyed by checkId (the CheckForShiny action's index in the macro)
    struct ShinyCheckState {
        cv::Mat prevDetectionFrame;
        double avgSimilarity = 1;
        int totalShinyChecks = 0;
    };
    std::map<size_t, ShinyCheckState> m_shinyChecks;
    cv::Mat m_detectionCrop; // Detection box from the latest frame, cropped before the green rectangle is drawn
    cv::Mat m_shinyPrevCrop, m_shinyCurCrop; // What was compared when a shiny was detected
    double m_shinySimilarity = 0, m_shinyAvgSimilarity = 0;
    double CalcSimilarity(const cv::Mat& img1, const cv::Mat& img2);
    double CalcChange(const cv::Mat& img1, const cv::Mat& img2);

    cv::Mat m_prevFrame;
    std::atomic<bool> m_checkingChange{false};
    std::atomic<bool> m_changeDetected{false};
};