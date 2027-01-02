// SPDX-License-Identifier: MIT

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <sys/resource.h>
#include <unistd.h>

#include <httplib.h>
#include <nlohmann/json.hpp>
#include <openvino/genai/chat_history.hpp>
#include <openvino/genai/automatic_speech_recognition/pipeline.hpp>
#include <openvino/genai/llm_pipeline.hpp>
#include <openvino/genai/visual_language/pipeline.hpp>
#include <openvino/openvino.hpp>
#include <openvino/opsets/opset1.hpp>
#include <openssl/evp.h>
#include <png.h>
#include <sndfile.h>

int serve_onnx(pid_t parent);

// The scheduler picks the cores, so bound the threads instead.
extern const int cpu_threads = 2;

namespace ov {
// Exported by the pinned runtime, whose public headers leave it out.
std::vector<std::vector<int>> get_proc_type_table();
}

using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;

static double elapsed_ms(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

static std::vector<float> audio_from_stdin() {
    SF_INFO format{};
    const std::unique_ptr<SNDFILE, decltype(&sf_close)> audio(
        sf_open_fd(STDIN_FILENO, SFM_READ, &format, SF_FALSE), sf_close);
    if (!audio || format.channels != 1 || format.samplerate != 16000
        || format.frames < 1 || format.frames > 60 * 16000
        || (format.format & SF_FORMAT_TYPEMASK) != SF_FORMAT_WAV
        || (format.format & SF_FORMAT_SUBMASK) != SF_FORMAT_PCM_16) {
        throw std::runtime_error("expected up to 60 seconds of mono 16 kHz PCM16 WAV");
    }
    std::vector<float> samples(static_cast<size_t>(format.frames));
    if (sf_readf_float(audio.get(), samples.data(), format.frames) != format.frames) {
        throw std::runtime_error("truncated WAV");
    }
    return samples;
}

// The GPU plugin's task executor ignores low-power efficiency cores and reads
// an empty table when the CPU affinity holds nothing else.
void require_host_cores(const std::string& device) {
    if (device != "GPU") {
        return;
    }
    // Columns: all, performance, efficiency, low-power efficiency, hyper-threads.
    const auto table = ov::get_proc_type_table();
    if (!table.empty() && table[0][0] > 0 && table[0][1] + table[0][2] + table[0][4] == 0) {
        throw std::runtime_error("the GPU needs a CPU core other than a low-power one");
    }
}

static ov::AnyMap cache_properties(const std::string& device, rlim_t maximum_mib) {
    require_host_cores(device);
    if (device == "CPU") {
        return {ov::inference_num_threads(cpu_threads)};
    }
    const rlim_t maximum_blob_bytes = maximum_mib << 20;
    const auto* path = std::getenv("ENZIMOS_OPENVINO_CACHE");
    if ((device != "NPU" && device != "GPU") || !path || path[0] != '/') {
        return {};
    }
    const rlimit limit{maximum_blob_bytes, maximum_blob_bytes};
    if (setrlimit(RLIMIT_FSIZE, &limit) != 0) {
        throw std::runtime_error("could not bound the device compiler cache");
    }
    return {ov::cache_dir(path)};
}

static ov::AnyMap text_properties(const std::filesystem::path& model, const std::string& device,
                                  size_t context) {
    auto properties = cache_properties(device, 3072);
    if (device == "NPU") {
        properties["MAX_PROMPT_LEN"] = static_cast<int>(context);
        properties["MIN_RESPONSE_LEN"] = 256;
        // Limit padding and compiler memory for the hybrid convolution/attention model.
        std::ifstream config(model / "config.json");
        if (config && Json::parse(config).value("model_type", "") == "lfm3_vl") {
            properties["PREFILL_HINT"] = std::string("DYNAMIC");
            properties["NPUW_LLM_PREFILL_CHUNK_SIZE"] = uint64_t{64};
        }
    }
    return properties;
}

static Json transcribe(const std::filesystem::path& model, const std::string& device) {
    const auto samples = audio_from_stdin();
    const auto started = Clock::now();
    ov::genai::ASRPipeline pipeline(model, device, cache_properties(device, 512));
    const auto load_ms = elapsed_ms(started);
    auto config = pipeline.get_generation_config();
    if (config.lang_to_id.count("<|en|>") != 0) {
        config.language = "<|en|>";
        config.task = "transcribe";
    }
    const auto inference = Clock::now();
    auto result = pipeline.generate(samples, config);
    return {{"text", result.texts.at(0)}, {"load_ms", load_ms},
            {"inference_ms", elapsed_ms(inference)}};
}

template <typename Pipeline>
static Json generate(const std::filesystem::path& model, const std::string& device) {
    // This command is used by qualification. Keep its input and output bounded.
    std::string prompt(16385, '\0');
    std::cin.read(prompt.data(), static_cast<std::streamsize>(prompt.size()));
    const auto count = std::cin.gcount();
    if (count < 1 || count > 16384) {
        throw std::runtime_error("expected a UTF-8 prompt of up to 16 KiB");
    }
    prompt.resize(static_cast<size_t>(count));
    const auto started = Clock::now();
    auto properties = text_properties(model, device, 1024);
    Pipeline pipeline(model, device, properties);
    const auto load_ms = elapsed_ms(started);
    auto config = pipeline.get_generation_config();
    config.max_new_tokens = 64;
    config.do_sample = false;
    const auto inference = Clock::now();
    auto result = pipeline.generate(prompt, ov::genai::generation_config(config));
    return {{"text", result.texts.at(0)}, {"load_ms", load_ms},
            {"inference_ms", elapsed_ms(inference)},
            {"ttft_ms", result.perf_metrics.get_ttft().mean},
            {"tokens_per_second", result.perf_metrics.get_throughput().mean}};
}

static std::string wire(const Json& value) {
    return value.dump(-1, ' ', false, Json::error_handler_t::replace);
}

static Json delta(const std::string& model, const std::string& text, const Json& reason) {
    return {{"object", "chat.completion.chunk"}, {"model", model},
            {"choices", {{{"index", 0}, {"delta", {{"content", text}}},
                          {"finish_reason", reason}}}}};
}

static ov::Tensor png_image_from_url(const std::string& url) {
    constexpr std::string_view prefix("data:image/png;base64,");
    if (url.compare(0, prefix.size(), prefix) != 0) {
        throw std::invalid_argument("expected an inline PNG image");
    }
    const auto encoded = std::string_view(url).substr(prefix.size());
    if (encoded.empty() || encoded.size() > 224 * 1024 || encoded.size() % 4 != 0) {
        throw std::invalid_argument("invalid image size");
    }
    std::vector<unsigned char> decoded(encoded.size() / 4 * 3);
    const auto count = EVP_DecodeBlock(decoded.data(),
        reinterpret_cast<const unsigned char*>(encoded.data()), static_cast<int>(encoded.size()));
    if (count < 1) {
        throw std::invalid_argument("invalid image encoding");
    }
    const auto padding = encoded.back() != '=' ? 0 : (encoded[encoded.size() - 2] == '=' ? 2 : 1);
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    const std::unique_ptr<png_image, decltype(&png_image_free)> cleanup(&image, png_image_free);
    if (count <= padding
        || !png_image_begin_read_from_memory(&image, decoded.data(), static_cast<size_t>(count - padding))) {
        throw std::invalid_argument("invalid PNG image");
    }
    if (image.width == 0 || image.height == 0 || image.width > 640 || image.height > 640) {
        throw std::invalid_argument("image exceeds 640 by 640 pixels");
    }
    image.format = PNG_FORMAT_RGB;
    ov::Tensor pixels(ov::element::u8, {1, image.height, image.width, 3});
    if (!png_image_finish_read(&image, nullptr, pixels.data(), 0, nullptr)) {
        throw std::invalid_argument("could not decode PNG pixels");
    }
    return pixels;
}

static std::vector<ov::Tensor> prepare_messages(Json& messages) {
    auto& last = messages.back();
    auto& content = last.at("content");
    if (!content.is_array()) {
        return {};
    }
    if (last.at("role") != "user" || content.size() != 2
        || content[0].at("type") != "text" || content[1].at("type") != "image_url") {
        throw std::invalid_argument("expected text and one inline PNG in the last user message");
    }
    auto image = png_image_from_url(content[1].at("image_url").at("url").get<std::string>());
    auto text = content[0].at("text").get<std::string>();
    content = std::move(text);
    return {image};
}

static int serve(const std::filesystem::path& model, const std::string& device,
                 const std::string& socket, size_t context) {
    auto properties = text_properties(model, device, context);
    ov::genai::VLMPipeline pipeline(model, device, properties);
    auto tokenizer = pipeline.get_tokenizer();
    httplib::Server server;
    server.set_address_family(AF_UNIX);
    server.set_payload_max_length(256 * 1024);
    server.set_read_timeout(10, 0);
    server.set_write_timeout(10, 0);
    server.set_keep_alive_max_count(1);
    server.new_task_queue = [] { return new httplib::ThreadPool(1, 2); };
    server.Get("/health", [](const auto&, auto& response) {
        response.set_content("{\"status\":\"ok\"}", "application/json");
    });
    server.Post("/v1/chat/completions", [&](const auto& request, auto& response) {
        try {
            const auto body = Json::parse(request.body);
            const auto model_id = body.at("model").template get<std::string>();
            auto messages = body.at("messages");
            if (!messages.is_array() || messages.empty()) {
                throw std::invalid_argument("messages required");
            }
            const auto images = prepare_messages(messages);
            using ov::genai::JsonContainer;
            ov::genai::ChatHistory history(JsonContainer::from_json_string(messages.dump()));
            history.set_extra_context(JsonContainer::from_json_string("{\"enable_thinking\":false}"));
            auto config = pipeline.get_generation_config();
            const auto max_tokens = body.at("max_tokens").template get<size_t>();
            if (max_tokens < 1 || max_tokens > (device == "NPU" ? 256 : 512) || max_tokens >= context) {
                throw std::invalid_argument("invalid output limit");
            }
            const auto prompt = tokenizer.apply_chat_template(history, true);
            const auto encoded = tokenizer.encode(prompt, ov::genai::add_special_tokens(false));
            // Reserve visual tokens before submitting the multimodal prompt.
            const size_t visual_tokens = images.empty() ? 0 : (device == "NPU" ? 768 : 2048);
            const auto prompt_capacity = device == "NPU" ? context : context - max_tokens;
            if (visual_tokens >= prompt_capacity
                || encoded.input_ids.get_size() > prompt_capacity - visual_tokens) {
                throw std::invalid_argument("input exceeds context");
            }
            config.max_new_tokens = max_tokens;
            if (body.contains("temperature")) {
                config.temperature = body.at("temperature").template get<float>();
                config.do_sample = config.temperature > 0;
            }
            if (body.contains("top_p")) {
                config.top_p = body.at("top_p").template get<float>();
            }
            if (body.contains("top_k")) {
                config.top_k = body.at("top_k").template get<size_t>();
            }
            if (body.contains("repetition_penalty")) {
                config.repetition_penalty = body.at("repetition_penalty").template get<float>();
            }
            if (body.contains("seed")) {
                config.rng_seed = body.at("seed").template get<size_t>();
            }
            if (body.contains("stop_token_ids")) {
                for (const auto& token : body.at("stop_token_ids")) {
                    config.stop_token_ids.insert(token.template get<int64_t>());
                }
            }
            if (body.value("stream", false)) {
                response.set_header("Cache-Control", "no-store");
                response.set_chunked_content_provider("text/event-stream",
                    [&, history, images, config, model_id](size_t, httplib::DataSink& sink) {
                        auto send = [&](const std::string& event) {
                            const auto line = "data: " + event + "\n\n";
                            return sink.write(line.data(), line.size());
                        };
                        auto streamer = [&](std::string piece) {
                            return send(wire(delta(model_id, piece, nullptr)))
                                ? ov::genai::StreamingStatus::RUNNING
                                : ov::genai::StreamingStatus::STOP;
                        };
                        try {
                            auto result = pipeline.generate(
                                history, ov::genai::images(images),
                                ov::genai::generation_config(config), ov::genai::streamer(streamer));
                            const auto count = result.perf_metrics.get_num_generated_tokens();
                            if (!send(wire(delta(model_id, "", count >= config.max_new_tokens ? "length" : "stop")))
                                || !send("[DONE]")) {
                                return false;
                            }
                        } catch (const std::exception&) {
                            return false;
                        }
                        sink.done();
                        return true;
                    });
                return;
            }

            auto result = pipeline.generate(
                history, ov::genai::images(images), ov::genai::generation_config(config));
            const auto count = result.perf_metrics.get_num_generated_tokens();
            const auto reply = Json{
                {"object", "chat.completion"}, {"model", model_id},
                {"choices", {{{"index", 0}, {"message", {{"role", "assistant"},
                    {"content", result.texts.at(0)}}},
                    {"finish_reason", count >= config.max_new_tokens ? "length" : "stop"}}}},
                {"usage", {{"completion_tokens", count}}},
            };
            response.set_content(wire(reply), "application/json");
        } catch (const std::invalid_argument&) {
            response.status = 400;
            response.set_content("{\"error\":\"input exceeds the OpenVINO context or output limit\"}",
                                 "application/json");
        } catch (const std::exception&) {
            response.status = 503;
            response.set_content("{\"error\":\"OpenVINO generation failed\"}", "application/json");
        }
    });
    return server.listen(socket, 80) ? EXIT_SUCCESS : EXIT_FAILURE;
}

static Json devices() {
    ov::Core core;
    auto detected = core.get_available_devices();
    Json unavailable = Json::object();
    const auto is_npu = [](const std::string& device) {
        return device == "NPU" || device.compare(0, 4, "NPU.") == 0;
    };
    if (std::any_of(detected.begin(), detected.end(), is_npu)) {
        try {
            auto input = std::make_shared<ov::opset1::Parameter>(ov::element::f16, ov::Shape{1, 16});
            auto relu = std::make_shared<ov::opset1::Relu>(input);
            auto model = std::make_shared<ov::Model>(ov::OutputVector{relu}, ov::ParameterVector{input});
            core.compile_model(model, "NPU");
        } catch (const std::exception& error) {
            std::cerr << "NPU compiler probe: " << error.what() << '\n';
            detected.erase(std::remove_if(detected.begin(), detected.end(), is_npu), detected.end());
            unavailable["npu"] = "compiler-unavailable";
        }
    }
    return {{"devices", detected}, {"runtime", ov::get_openvino_version().buildNumber},
            {"unavailable", unavailable}};
}

int main(int argc, char** argv) try {
    Json result;
    if (argc == 3 && std::string_view(argv[1]) == "serve-onnx") {
        return serve_onnx(std::stoi(argv[2]));
    }
    if (argc == 2 && std::string_view(argv[1]) == "devices") {
        result = devices();
    } else if (argc == 6 && std::string_view(argv[1]) == "serve-vlm") {
        const std::string device(argv[3]);
        const auto context = std::stoul(argv[5]);
        if ((device != "CPU" && device != "GPU" && device != "NPU")
            || context < 1024 || context > 131072) {
            throw std::runtime_error("invalid device or context");
        }
        return serve(argv[2], device, argv[4], context);
    } else if (argc == 4) {
        const std::string_view operation(argv[1]);
        const std::string device(argv[3]);
        if (device != "CPU" && device != "GPU" && device != "NPU") {
            throw std::runtime_error("expected a CPU, GPU or NPU device");
        }
        if (operation == "transcribe") {
            result = transcribe(argv[2], device);
        } else if (operation == "generate") {
            result = generate<ov::genai::LLMPipeline>(argv[2], device);
        } else if (operation == "generate-vlm") {
            result = generate<ov::genai::VLMPipeline>(argv[2], device);
        } else {
            throw std::runtime_error("unknown OpenVINO operation");
        }
    } else {
        throw std::runtime_error("usage: enzimos-openvino devices | {transcribe,generate,generate-vlm} MODEL_DIR DEVICE");
    }
    std::cout << result.dump(-1, ' ', false, Json::error_handler_t::replace) << '\n';
    return std::cout ? EXIT_SUCCESS : EXIT_FAILURE;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return EXIT_FAILURE;
}
