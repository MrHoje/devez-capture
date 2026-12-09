#include "ocr_onnx.h"
#include "ocr_resources.h"
#include "ocr_runtime.h"

#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <mutex>
#include <stdexcept>

namespace {
using Quad = std::array<cv::Point2f, 4>;
constexpr int recognitionHeight = 48;

std::vector<std::wstring> Alphabet(std::string_view utf8) {
    const auto size = static_cast<int>(utf8.size());
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), size, nullptr, 0);
    if (!count) throw std::runtime_error("Invalid OCR alphabet");
    std::wstring decoded(count, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), size, decoded.data(), count);
    std::vector<std::wstring> alphabet(1);  // CTC blank, then the trained alphabet and space.
    for (size_t start = 0; start < decoded.size();) {
        const auto end = decoded.find(L'\n', start);
        auto symbol = std::wstring_view(decoded).substr(start, end == decoded.npos ? end : end - start);
        if (symbol.ends_with(L'\r')) symbol.remove_suffix(1);
        if (!symbol.empty()) alphabet.emplace_back(symbol);
        if (end == decoded.npos) break;
        start = end + 1;
    }
    alphabet.emplace_back(L" ");
    return alphabet;
}

Quad Corners(const cv::RotatedRect& rect) {
    Quad corners;
    rect.points(corners.data());
    std::sort(corners.begin(), corners.end(), [](auto a, auto b) { return a.x < b.x; });
    if (corners[0].y > corners[1].y) std::swap(corners[0], corners[1]);
    if (corners[2].y > corners[3].y) std::swap(corners[2], corners[3]);
    return {corners[0], corners[2], corners[3], corners[1]};
}

std::vector<Quad> TextBoxes(const cv::Mat& probabilities, cv::Size original) {
    cv::Mat mask;
    cv::compare(probabilities, 0.3, mask, cv::CMP_GT);
    std::vector<std::vector<cv::Point>> contours;
    cv::findContours(mask, contours, cv::RETR_LIST, cv::CHAIN_APPROX_SIMPLE);
    std::vector<Quad> boxes;
    for (size_t i = 0; i < std::min<size_t>(1000, contours.size()); ++i) {
        auto rect = cv::minAreaRect(contours[i]);
        if (std::min(rect.size.width, rect.size.height) < 3) continue;
        const auto corners = Corners(rect);
        const auto region = rect.boundingRect() & cv::Rect(0, 0, probabilities.cols, probabilities.rows);
        if (region.empty()) continue;
        cv::Point points[4];
        for (int j = 0; j < 4; ++j) points[j] = {static_cast<int>(corners[j].x - region.x),
                                                  static_cast<int>(corners[j].y - region.y)};
        cv::Mat regionMask(region.size(), CV_8U, cv::Scalar(0));
        cv::fillConvexPoly(regionMask, points, 4, cv::Scalar(1));
        if (cv::mean(probabilities(region), regionMask)[0] < 0.6) continue;

        const float expansion = 1.5f * rect.size.area() / (rect.size.width + rect.size.height);
        rect.size.width += expansion;
        rect.size.height += expansion;
        if (std::min(rect.size.width, rect.size.height) < 5) continue;
        auto box = Corners(rect);
        for (auto& point : box) {
            point.x = std::clamp(std::round(point.x * original.width / probabilities.cols),
                                 0.f, static_cast<float>(original.width));
            point.y = std::clamp(std::round(point.y * original.height / probabilities.rows),
                                 0.f, static_cast<float>(original.height));
        }
        boxes.push_back(box);
    }
    std::sort(boxes.begin(), boxes.end(), [](const auto& a, const auto& b) { return a[0].y < b[0].y; });
    for (auto start = boxes.begin(); start != boxes.end();) {
        const auto end = std::find_if(start, boxes.end(), [&](const auto& box) { return box[0].y > (*start)[0].y + 10; });
        std::stable_sort(start, end, [](const auto& a, const auto& b) { return a[0].x < b[0].x; });
        start = end;
    }
    return boxes;
}

std::vector<float> Input(const cv::Mat& image, int width, const std::array<float, 3>& mean,
                         const std::array<float, 3>& deviation) {
    const size_t plane = static_cast<size_t>(width) * image.rows;
    std::vector<float> tensor(3 * plane);
    for (int y = 0; y < image.rows; ++y) {
        const auto* row = image.ptr<cv::Vec3b>(y);
        for (int x = 0; x < image.cols; ++x) {
            const auto offset = static_cast<size_t>(y) * width + x;
            for (size_t c = 0; c < 3; ++c)
                tensor[c * plane + offset] = (row[x][static_cast<int>(c)] / 255.f - mean[c]) / deviation[c];
        }
    }
    return tensor;
}

struct OcrSession {
    Ort::Session session;
    Ort::AllocatedStringPtr input, output;

    OcrSession(const Ort::Env& env, std::string_view model, const Ort::SessionOptions& options)
        : session(env, model.data(), model.size(), options),
          input(session.GetInputNameAllocated(0, Ort::AllocatorWithDefaultOptions())),
          output(session.GetOutputNameAllocated(0, Ort::AllocatorWithDefaultOptions())) {}

    Ort::Value Run(std::vector<float> data, int height, int width) {
        const int64_t shape[]{1, 3, height, width};
        const auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        auto tensor = Ort::Value::CreateTensor<float>(memory, data.data(), data.size(), shape, std::size(shape));
        const char* inputName = input.get();
        const char* outputName = output.get();
        return std::move(session.Run(Ort::RunOptions{nullptr}, &inputName, &tensor, 1, &outputName, 1)[0]);
    }
};

class PaddleReader {
    Ort::Env env{ORT_LOGGING_LEVEL_ERROR, "DevezCapture"};
    std::vector<std::wstring> alphabet;
    std::unique_ptr<OcrSession> detector, recognizer;

    void ReadLine(const cv::Mat& bgr, Quad box, RECT area, int line, std::vector<ReadWord>& words) {
        const auto width = static_cast<int>(std::max(cv::norm(box[1] - box[0]), cv::norm(box[2] - box[3])));
        const auto height = static_cast<int>(std::max(cv::norm(box[3] - box[0]), cv::norm(box[2] - box[1])));
        if (width <= 0 || height <= 0) return;
        const auto w = static_cast<float>(width), h = static_cast<float>(height);
        const Quad target{{{0, 0}, {w, 0}, {w, h}, {0, h}}};
        const auto transform = cv::getPerspectiveTransform(box.data(), target.data());
        cv::Mat crop;
        cv::warpPerspective(bgr, crop, transform, {width, height}, cv::INTER_CUBIC, cv::BORDER_REPLICATE);
        const bool rotated = height >= width * 1.5;
        if (rotated) cv::rotate(crop, crop, cv::ROTATE_90_COUNTERCLOCKWISE);
        cv::cvtColor(crop, crop, cv::COLOR_BGR2RGB);
        const auto scaled = static_cast<double>(recognitionHeight) * crop.cols / crop.rows;
        const int inputWidth = static_cast<int>(std::clamp(scaled, 320.0, 3200.0));
        const int usedWidth = std::min(static_cast<int>(std::ceil(scaled)), inputWidth);
        cv::resize(crop, crop, {usedWidth, recognitionHeight});
        auto output = recognizer->Run(Input(crop, inputWidth, {0.5f, 0.5f, 0.5f}, {0.5f, 0.5f, 0.5f}),
                                      recognitionHeight, inputWidth);
        const auto dims = output.GetTensorTypeAndShapeInfo().GetShape();
        if (dims.size() != 3 || dims[0] != 1 || dims[1] <= 0 || dims[2] != static_cast<int64_t>(alphabet.size()))
            throw std::runtime_error("Unexpected OCR recognizer output");
        const auto* scores = output.GetTensorData<float>();
        const auto inverse = transform.inv();
        const float stepWidth = static_cast<float>(inputWidth) / static_cast<float>(dims[1]);
        std::wstring word;
        int64_t first{}, last{};
        const auto emit = [&] {
            if (word.empty()) return;
            const float left = std::clamp((first - 0.5f) * stepWidth / usedWidth, 0.f, 1.f);
            const float right = std::clamp((last + 1.5f) * stepWidth / usedWidth, 0.f, 1.f);
            const Quad upright = rotated ? Quad{{{0, h * (1 - right)}, {w, h * (1 - right)},
                                                   {w, h * (1 - left)}, {0, h * (1 - left)}}}
                                           : Quad{{{w * left, 0}, {w * right, 0}, {w * right, h}, {w * left, h}}};
            std::vector<cv::Point2f> original;
            cv::perspectiveTransform(std::vector<cv::Point2f>(upright.begin(), upright.end()), original, inverse);
            const auto rect = cv::boundingRect(original);
            RECT bounds{area.left + rect.x, area.top + rect.y,
                        area.left + rect.x + rect.width, area.top + rect.y + rect.height};
            // The display uses one height for a horizontal line, including the gaps between its words.
            if (!rotated) {
                bounds.top = area.top + static_cast<LONG>(std::floor(std::min(box[0].y, box[1].y)));
                bounds.bottom = area.top + static_cast<LONG>(std::ceil(std::max(box[2].y, box[3].y)));
            }
            if (IntersectRect(&bounds, &bounds, &area)) words.push_back({bounds, std::move(word), line});
            word.clear();
        };
        size_t previous{};
        for (int64_t j = 0; j < dims[1]; ++j) {
            const auto* row = scores + j * dims[2];
            const auto token = static_cast<size_t>(std::max_element(row, row + dims[2]) - row);
            if (token && token != previous) {
                if (alphabet[token] == L" ") emit();
                else {
                    if (word.empty()) first = j;
                    word += alphabet[token];
                    last = j;
                }
            } else if (token && !word.empty()) last = j;
            previous = token;
        }
        emit();
    }

public:
    explicit PaddleReader(HMODULE bundle) : alphabet(Alphabet(OcrResource(bundle, OCR_ALPHABET))) {
        env.DisableTelemetryEvents();
        Ort::SessionOptions options;
        SYSTEM_INFO system{};
        GetSystemInfo(&system);
        options.SetIntraOpNumThreads(std::clamp(static_cast<int>(system.dwNumberOfProcessors), 1, 4));
        options.SetInterOpNumThreads(1);
        options.AddConfigEntry("session.intra_op.allow_spinning", "0");
        options.AddConfigEntry("session.inter_op.allow_spinning", "0");
        detector = std::make_unique<OcrSession>(env, OcrResource(bundle, OCR_DETECTOR), options);
        recognizer = std::make_unique<OcrSession>(env, OcrResource(bundle, OCR_RECOGNIZER), options);
    }

    std::vector<ReadWord> Read(const Image& image, RECT area) {
        const auto& bmi = image.info.bmiHeader;
        const RECT bounds{0, 0, bmi.biWidth, -bmi.biHeight};
        if (!image.pixels || !IntersectRect(&area, &area, &bounds)) return {};
        const cv::Mat pixels(bounds.bottom, bounds.right, CV_8UC4, image.pixels);
        cv::Mat bgr, rgb;
        cv::cvtColor(pixels(cv::Rect(area.left, area.top, area.right - area.left, area.bottom - area.top)),
                     bgr, cv::COLOR_BGRA2BGR);
        const auto scale = std::min(std::max(1.0, 64.0 / std::min(bgr.cols, bgr.rows)), 4000.0 / std::max(bgr.cols, bgr.rows));
        const auto strideSize = [scale](int length) {
            return std::max(32, 32 * static_cast<int>(std::nearbyint(static_cast<int>(length * scale) / 32.0)));
        };
        cv::resize(bgr, rgb, {strideSize(bgr.cols), strideSize(bgr.rows)});
        cv::cvtColor(rgb, rgb, cv::COLOR_BGR2RGB);
        auto output = detector->Run(Input(rgb, rgb.cols, {0.485f, 0.456f, 0.406f}, {0.229f, 0.224f, 0.225f}),
                                    rgb.rows, rgb.cols);
        const auto dims = output.GetTensorTypeAndShapeInfo().GetShape();
        if (dims.size() != 4 || dims[0] != 1 || dims[1] != 1 || dims[2] != rgb.rows || dims[3] != rgb.cols)
            throw std::runtime_error("Unexpected OCR detector output");
        const cv::Mat probabilities(rgb.rows, rgb.cols, CV_32F, output.GetTensorMutableData<float>());
        const auto boxes = TextBoxes(probabilities, bgr.size());
        std::vector<ReadWord> words;
        int line{};
        for (const auto& box : boxes) ReadLine(bgr, box, area, line++, words);
        return words;
    }
};
}

CaptureText ReadCaptureText(const Image& image, RECT area, HMODULE bundle) {
    try {
        static std::mutex mutex;
        std::scoped_lock lock(mutex);
        if (!bundle) {
            static HMODULE package{};
            if (!package) {
                const auto installed = LoadAppOcrPackage();
                if (!installed.module)
                    return {installed.present ? OcrModelState::Failed : OcrModelState::Missing, ReadText(image, area)};
                package = installed.module;
            }
            bundle = package;
        }
        if (OcrResource(bundle, OCR_DETECTOR).empty() || OcrResource(bundle, OCR_RECOGNIZER).empty() ||
            OcrResource(bundle, OCR_ALPHABET).empty() || OcrResource(bundle, OCR_RUNTIME).empty())
            return {OcrModelState::Missing, ReadText(image, area)};
        static const auto reader = [bundle]() -> std::unique_ptr<PaddleReader> {
            try {
                const auto runtime = LoadOcrRuntime(bundle);
                const auto entry = runtime ? GetProcAddress(runtime, "OrtGetApiBase") : nullptr;
                if (!entry) return {};
                const auto* api = reinterpret_cast<decltype(&OrtGetApiBase)>(entry)()->GetApi(ORT_API_VERSION);
                if (!api) return {};
                Ort::InitApi(api);
                return std::make_unique<PaddleReader>(bundle);
            } catch (const std::exception&) {
                return {};
            }
        }();
        if (reader) return {OcrModelState::Ready, reader->Read(image, area)};
    } catch (const std::exception&) {
        // Keep extraction available if the bundled runtime or a particular inference fails.
    }
    return {OcrModelState::Failed, ReadText(image, area)};
}
