#include <memory>
#include <print>

#include <opencv2/imgcodecs.hpp>

#include <ocr_pipeline/ocr_pipeline.hpp>
#include <text_detection/pp_ocrv6.hpp>
#include <text_recognition/pp_ocrv6.hpp>

int main() {
    cv::Mat image = cv::imread("word.png");
    if (image.empty()) {
        std::println(stderr, "Failed to read word.png");
        return 1;
    }

    ppcpp::OcrPipeline pipeline(
        std::make_unique<ppcpp::PPOCRv6TextDetection>(
            ppcpp::PPOCRv6TDVariant::SMALL
        ),
        std::make_unique<ppcpp::PPOCRv6TextRecognition>(
            ppcpp::PPOCRv6TRVariant::SMALL
        )
    );

    const ppcpp::OcrResult result = pipeline.predict(image);
    for (const ppcpp::OcrLine& line : result.lines) {
        std::println("{}", line.text);
    }
    return 0;
}
