#include "VideoStream.h"
#include "Logging.h"
#include <opencv2/opencv.hpp>
#include <algorithm>
#include <cfloat>
#include <iostream>
#include <thread>
#include <wx/string.h>
#include <windows.h>

VideoStream::VideoStream(){
    Log("VideoStream Instantiated");
}

VideoStream::~VideoStream(){
    StopCapture();
}

int VideoStream::GetWebcamCount() {
    /* Opening captures while debugging with GDB takes a really long time
       and I dont really care enough to troubleshoot it more than I 
       already have since it works fine without a debugger attached.
       If a debugger is present counting the webcams is just skipped.
       Defaulted to 2 because assumption is 1 webcam + 1 virtual cam
    */
    if (IsDebuggerPresent()) return 2;

    int maxTested = 10;
    int count = 0;
    for (int i = 0; i < maxTested; i++) {
        cv::VideoCapture cap(i);
        if (cap.isOpened()) {
            count++;
            cap.release();
        }
    }
    Log(wxString::Format("Detected Webcams: %d", count));
    return count;
}

void VideoStream::StartCapture(int deviceIndex) {
    Log(wxString::Format("Starting capture on device %d", deviceIndex));
    m_stopCapture = false;

    m_captureThread = std::thread([this, deviceIndex]() {
        cv::VideoCapture cap(deviceIndex, cv::CAP_ANY);
        cap.set(cv::CAP_PROP_FRAME_WIDTH, 854);
        cap.set(cv::CAP_PROP_FRAME_HEIGHT, 480);

        if (!cap.isOpened()) {
            Log("ERROR: Could not open camera.");
            std::cerr << "ERROR: Could not open camera." << std::endl;
            return;
        }

        // Let the camera warmup before trusting any frames
        cv::Mat warmup;
        for (int i = 0; i < 10 && !m_stopCapture; i++) {
            cap.read(warmup);
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }

        Log(wxString::Format("Camera opened %.0fx%.0f", cap.get(cv::CAP_PROP_FRAME_WIDTH), cap.get(cv::CAP_PROP_FRAME_HEIGHT) ));
        auto lastFpsTime = std::chrono::steady_clock::now();
        double currentFps = 0.0;

        while (!m_stopCapture) {
            cv::Mat tempFrame;
            bool readOk = cap.read(tempFrame);
            if (!readOk || tempFrame.empty()) continue;

            // // Measure actual time since the previous accepted frame
            // auto now = std::chrono::steady_clock::now();
            // double deltaSec = std::chrono::duration<double>(now - lastFpsTime).count();
            // lastFpsTime = now;
            // if (deltaSec > 0.0) {
            //     double instantFps = 1.0 / deltaSec;
            //     currentFps = (currentFps == 0.0) ? instantFps : (currentFps * 0.9 + instantFps * 0.1);
            // }
            // cv::putText(tempFrame, cv::format("FPS: %.1f", currentFps), cv::Point(10, 50), cv::FONT_HERSHEY_SIMPLEX, 1, cv::Scalar(0, 255, 0), 3);

            cv::Rect rect(m_rectX, m_rectY, m_rectW, m_rectH);
            rect = rect & cv::Rect(0, 0, tempFrame.cols, tempFrame.rows);

            // Keep a clean copy of the detection box before the rectangle is drawn over it,
            // otherwise the green border becomes part of what shiny detection compares
            cv::Mat detectionCrop;
            if (rect.width > 0 && rect.height > 0) {
                detectionCrop = tempFrame(rect).clone();
            }

            //Draw detection rectangle
            cv::rectangle(tempFrame, rect, cv::Scalar(0,255,0), 4);

            {
                std::lock_guard<std::mutex> lock(m_frameMutex);
                m_frame = tempFrame;
                m_detectionCrop = detectionCrop;
            }

            // Comparing frame to the previous frame to see if a big change happened
            if (m_checkingChange) {
                cv::Mat prevFrameCopy;
                {
                    std::lock_guard<std::mutex> lock(m_frameMutex);
                    prevFrameCopy = m_prevFrame;
                }

                if (prevFrameCopy.empty()) {
                    // First frame since checking started, just set m_prevFrame
                    std::lock_guard<std::mutex> lock(m_frameMutex);
                    m_prevFrame = tempFrame.clone();
                } else {
                    double similarity = CalcChange(prevFrameCopy, tempFrame);
                    //Log(wxString::Format("Sim: %f", similarity));
                    if (similarity < 0.85) {
                        m_changeDetected = true;
                    }
                    std::lock_guard<std::mutex> lock(m_frameMutex);
                    m_prevFrame = tempFrame.clone();
                }
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }

        cap.release();
        Log(wxString::Format("Capture stopped on device %d", deviceIndex));
    });
}

static wxImage ToWxImage(const cv::Mat& bgrImage) {
    if (bgrImage.empty()) {
        return wxImage();
    }

    cv::Mat rgbFrame;
    cv::cvtColor(bgrImage, rgbFrame, cv::COLOR_BGR2RGB);
    unsigned char* wxData = (unsigned char*)malloc(rgbFrame.rows * rgbFrame.cols * 3);
    if (!wxData) {
        return wxImage();
    }

    std::memcpy(wxData, rgbFrame.data, rgbFrame.rows * rgbFrame.cols * 3);

    return wxImage(rgbFrame.cols, rgbFrame.rows, wxData, false);
}

wxImage VideoStream::GetWxImageFromFrame(){
    cv::Mat frameCopy;
    {
        std::unique_lock<std::mutex> lock(m_frameMutex, std::try_to_lock);
        if (!lock.owns_lock() || m_frame.empty()) {
            return wxImage();
        }
        m_frame.copyTo(frameCopy);
    }
    return ToWxImage(frameCopy);
}

ShinyDebugInfo VideoStream::GetShinyDebugInfo() {
    return {ToWxImage(m_shinyPrevCrop), ToWxImage(m_shinyCurCrop), m_shinySimilarity, m_shinyAvgSimilarity};
}

// Compares the previous detection box (img1) to the current one (img2), below 0.9 means shiny.
// Structure score catches text changes, color score catches sprite palette swaps.
double VideoStream::CalcSimilarity(const cv::Mat& img1, const cv::Mat& img2) {
    constexpr int kMaxSearchPx = 4;       // alignment search range
    constexpr double kBlurSigma = 1.2;    // reduces webcam noise
    constexpr double kDetailSigma = 5.0;  // structure only compares detail finer than this, in px
    constexpr double kFlatStd = 8.0;      // below this a box has no detail
    constexpr double kTexturedStd = 20.0; // above this a box has detail
    constexpr double kFlatMeanDiff = 80.0;// brightness change that counts between two blank boxes
    constexpr double kChromaDiff = 15.0;  // Lab color distance that counts as a changed pixel
    constexpr double kMaxChromaShift = 20.0;   // largest white balance drift to ignore, in Lab units
    constexpr double kShinyChangedFrac = 0.05; // fraction of changed pixels that means shiny

    // Structure
    cv::Mat prevBlurred, curBlurred;
    cv::GaussianBlur(img1, prevBlurred, {0, 0}, kBlurSigma);
    cv::GaussianBlur(img2, curBlurred, {0, 0}, kBlurSigma);
    prevBlurred.convertTo(prevBlurred, CV_32FC3);
    curBlurred.convertTo(curBlurred, CV_32FC3);

    // Remove the coarse layout, otherwise different lines of text look alike once blurred
    cv::Mat prevDetail, curDetail;
    cv::GaussianBlur(prevBlurred, prevDetail, {0, 0}, kDetailSigma);
    cv::GaussianBlur(curBlurred, curDetail, {0, 0}, kDetailSigma);
    cv::subtract(prevBlurred, prevDetail, prevDetail);
    cv::subtract(curBlurred, curDetail, curDetail);

    // Find the best alignment within +-search px
    int search = std::min(kMaxSearchPx, (std::min(curBlurred.cols, curBlurred.rows) - 1) / 4);
    cv::Rect inner(search, search, curBlurred.cols - 2 * search, curBlurred.rows - 2 * search);
    std::vector<cv::Mat> prevChannels, curChannels;
    cv::split(prevDetail, prevChannels);
    cv::split(curDetail(inner), curChannels);
    cv::Mat corrMap, channelMap;
    for (int i = 0; i < 3; i++) {
        cv::matchTemplate(prevChannels[i], curChannels[i], channelMap, cv::TM_CCOEFF_NORMED);
        corrMap = i ? corrMap + channelMap : channelMap.clone();
    }
    double corr;
    cv::Point best;
    cv::minMaxLoc(corrMap / 3.0, nullptr, &corr, nullptr, &best);
    cv::Rect prevMatchedRect(best, inner.size());

    // Correlation is meaningless on blank boxes
    cv::Mat prevGray, curGray;
    cv::cvtColor(prevBlurred(prevMatchedRect), prevGray, cv::COLOR_BGR2GRAY);
    cv::cvtColor(curBlurred(inner), curGray, cv::COLOR_BGR2GRAY);
    cv::Scalar mean1, std1, mean2, std2;
    cv::meanStdDev(prevGray, mean1, std1);
    cv::meanStdDev(curGray, mean2, std2);
    double stdMax = std::max(std1[0], std2[0]), stdMin = std::min(std1[0], std2[0]);

    double structScore;
    if (stdMax < kFlatStd) {
        structScore = std::abs(mean1[0] - mean2[0]) > kFlatMeanDiff ? 0.0 : 1.0; // both blank
    } else if (stdMin < kFlatStd && stdMax >= kTexturedStd) {
        structScore = 0.5; // detail appeared or disappeared
    } else {
        structScore = (corr + 1.0) / 2.0; // TM_CCOEFF_NORMED range is [-1,1]
    }

    // Color
    // Count the pixels whose color changed, ignoring small global saturation and white balance drift
    auto chroma = [](const cv::Mat& img) {
        cv::Mat lab, ab(img.size(), CV_32FC2);
        cv::cvtColor(img / 255.0, lab, cv::COLOR_BGR2Lab);
        cv::mixChannels(lab, ab, {1, 0, 2, 1}); // keep a and b, drop lightness
        return ab;
    };
    cv::Mat prevChroma = chroma(prevBlurred), curChroma = chroma(curBlurred(inner));
    cv::Mat prevMatched = prevChroma(prevMatchedRect);

    // Fit cur = gain * prev + shift, gain covers saturation drift and shift covers white balance drift
    cv::Mat prevCentered, curCentered;
    cv::subtract(prevMatched, cv::mean(prevMatched), prevCentered);
    cv::subtract(curChroma, cv::mean(curChroma), curCentered);
    double variance = prevCentered.dot(prevCentered);
    double gain = variance > 0 ? std::clamp(prevCentered.dot(curCentered) / variance, 0.75, 1.33) : 1.0;

    // Median shift so a shiny's changed pixels don't pull it
    std::vector<cv::Mat> shiftChannels;
    cv::split(curChroma - gain * prevMatched, shiftChannels);
    cv::Vec2f shift;
    for (int i = 0; i < 2; i++) {
        std::vector<float> values(shiftChannels[i].begin<float>(), shiftChannels[i].end<float>());
        std::nth_element(values.begin(), values.begin() + values.size() / 2, values.end());
        shift[i] = values[values.size() / 2];
    }
    double shiftLength = cv::norm(shift);
    if (shiftLength > kMaxChromaShift) shift *= (float)(kMaxChromaShift / shiftLength);

    // Each pixel can match any of its 3x3 neighbors in prev, this absorbs subpixel shifts
    cv::Mat predicted;
    cv::copyMakeBorder(gain * prevChroma, predicted, 1, 1, 1, 1, cv::BORDER_REPLICATE);
    cv::add(predicted, cv::Scalar(shift[0], shift[1]), predicted);
    cv::Mat closest(curChroma.size(), CV_32F, cv::Scalar(FLT_MAX));
    for (int offsetY = 0; offsetY <= 2; offsetY++) {
        for (int offsetX = 0; offsetX <= 2; offsetX++) {
            std::vector<cv::Mat> diff;
            cv::split(curChroma - predicted(prevMatchedRect + cv::Point(offsetX, offsetY)), diff);
            cv::Mat distance;
            cv::magnitude(diff[0], diff[1], distance);
            closest = cv::min(closest, distance);
        }
    }
    cv::Mat changed = closest > kChromaDiff;
    // A shiny changes whole regions, drop isolated changed pixels from noise and edges
    cv::erode(changed, changed, cv::getStructuringElement(cv::MORPH_CROSS, {3, 3}));
    double changedFrac = (double)cv::countNonZero(changed) / changed.total();
    double colorScore = 1.0 - changedFrac * (0.1 / kShinyChangedFrac); // kShinyChangedFrac maps to 0.9

    return std::clamp(std::min(structScore, colorScore), 0.0, 1.0);
}

// A lightweight change detector compared to CalcSimilarity
double VideoStream::CalcChange(const cv::Mat& img1, const cv::Mat& img2) {
    // Smaller working resoulution
    constexpr int kWorkSize = 160;

    cv::Mat g1, g2;
    cv::cvtColor(img1, g1, cv::COLOR_BGR2GRAY);
    cv::cvtColor(img2, g2, cv::COLOR_BGR2GRAY);
    cv::resize(g1, g1, cv::Size(kWorkSize, kWorkSize), 0, 0, cv::INTER_AREA);
    cv::resize(g2, g2, cv::Size(kWorkSize, kWorkSize), 0, 0, cv::INTER_AREA);

    // Color/brightness diff
    cv::Mat diff;
    cv::absdiff(g1, g2, diff);
    double meanDiff = cv::mean(diff)[0];
    double colorScore = 1.0 - (meanDiff / 255.0);

    // Texture/variance collapse: a flash (bright or dark from encounter starting) flattens the frame
    cv::Scalar mean1, stddev1, mean2, stddev2;
    cv::meanStdDev(g1, mean1, stddev1);
    cv::meanStdDev(g2, mean2, stddev2);
    double std1 = stddev1[0], std2 = stddev2[0];

    // Ratio of the smaller std to the larger; near 1.0 = similar texture level,
    // near 0.0 = one frame lost (or gained) most of its texture
    double textureScore = (std::max(std1, std2) < 1e-3)
        ? 1.0 // both frames are already flat; nothing to compare, don't penalize
        : std::min(std1, std2) / std::max(std1, std2);

    return std::min(colorScore, textureScore);
}

bool VideoStream::CheckShiny(const std::atomic<bool>& keepRunning, size_t checkId) {
    cv::Mat croppedFrame;
    {
        std::lock_guard<std::mutex> lock(m_frameMutex);
        if (m_detectionCrop.empty())
            return false;
        croppedFrame = m_detectionCrop.clone();
    }

    ShinyCheckState& state = m_shinyChecks[checkId];

    if (state.prevDetectionFrame.empty() || state.prevDetectionFrame.size() != croppedFrame.size()) {
        state.prevDetectionFrame = croppedFrame;
        Log(wxString::Format("First shiny check for action %zu assuming this is not shiny, if it is shiny you have 10 seconds to stop the macro", checkId + 1));

        //Sleep in small chunks to respond to the thread joining
        for (int i = 0; i < 10000; i += 50) {
            if (!keepRunning) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return false;
    }

    double similarity = CalcSimilarity(state.prevDetectionFrame, croppedFrame);
    Log(wxString::Format("Similarity Score (action %zu): %.2f", checkId + 1, similarity));

    if (similarity < 0.9){
        Log(wxString::Format("Average Score (action %zu): %.2f", checkId + 1, state.avgSimilarity));
        Log("!!! SHINY DETECTED !!!");
        m_shinyPrevCrop = state.prevDetectionFrame;
        m_shinyCurCrop = croppedFrame;
        m_shinySimilarity = similarity;
        m_shinyAvgSimilarity = state.avgSimilarity;
        return true;
    }

    state.totalShinyChecks += 1;
    state.avgSimilarity = state.avgSimilarity + ((similarity - state.avgSimilarity) / state.totalShinyChecks);

    state.prevDetectionFrame = croppedFrame;
    //cv::imshow("OpenCV debug view", croppedFrame);
    return false;
}

bool VideoStream::CheckChange() {
    // First call, start comparing frames in the cap loop
    if (!m_checkingChange.exchange(true)) {
        m_changeDetected = false;
        std::lock_guard<std::mutex> lock(m_frameMutex);
        m_prevFrame = cv::Mat();
        return false;
    }

    // Already watching, check if a big change was detected
    if (m_changeDetected.exchange(false)) {
        m_checkingChange = false;
        std::lock_guard<std::mutex> lock(m_frameMutex);
        m_prevFrame = cv::Mat();
        Log("Big change between frames detected");
        return true;
    }

    return false;
}

void VideoStream::StopCheckingChange() {
    if (m_checkingChange.exchange(false)) {
        m_changeDetected = false;
        std::lock_guard<std::mutex> lock(m_frameMutex);
        m_prevFrame = cv::Mat();
    }
}

void VideoStream::ResetDetectionFrame() {
    m_shinyChecks.clear();
}

void VideoStream::StopCapture() {
    m_stopCapture = true;
    if (m_captureThread.joinable()) m_captureThread.join();
}

void VideoStream::SwitchCamera(int deviceIndex) {
    StopCapture();

    {
        // Clear the old frame so GetWxImageFromFrame() doesn't briefly hand back
        // a stale frame from the previous camera while the new one warms up.
        std::lock_guard<std::mutex> lock(m_frameMutex);
        m_frame = cv::Mat();
        m_prevFrame = cv::Mat();
        m_detectionCrop = cv::Mat();
    }

    StartCapture(deviceIndex);
}