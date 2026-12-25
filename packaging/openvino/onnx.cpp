// SPDX-License-Identifier: MIT

#include <csignal>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <sys/prctl.h>
#include <unistd.h>

#include <nlohmann/json.hpp>
#include <openvino/openvino.hpp>

using Json = nlohmann::json;

extern const int cpu_threads;
void require_host_cores(const std::string& device);

namespace {

constexpr size_t max_model_bytes = 256 * 1024 * 1024;
constexpr size_t max_tensor_bytes = 64 * 1024 * 1024;

void receive(void* data, size_t size) {
    if (!std::cin.read(static_cast<char*>(data), static_cast<std::streamsize>(size))) {
        throw std::runtime_error("truncated ONNX worker input");
    }
}

void send(const Json& header) {
    std::cout << header.dump() << '\n';
}

std::filesystem::path receipt_path(size_t graph) {
    const auto* path = std::getenv("ENZIMOS_AI_ONNX_RECEIPTS");
    if (!path || path[0] != '/') {
        return {};
    }
    return std::filesystem::path(path) / (std::to_string(graph) + ".json");
}

Json load_receipt(size_t graph) {
    const auto path = receipt_path(graph);
    if (path.empty()) {
        return nullptr;
    }
    std::ifstream input(path);
    std::string bytes(16 * 1024, '\0');
    input.read(bytes.data(), bytes.size());
    if (!input.eof() || input.gcount() == 0) {
        return nullptr;
    }
    bytes.resize(input.gcount());
    auto receipt = Json::parse(bytes, nullptr, false);
    return receipt.is_discarded() ? Json(nullptr) : receipt;
}

void save_receipt(size_t graph, const Json& receipt) {
    const auto path = receipt_path(graph);
    const auto bytes = receipt.dump();
    if (path.empty() || bytes.size() >= 16 * 1024) {
        return;
    }
    const auto temporary = path.string() + "." + std::to_string(getpid()) + ".tmp";
    const auto fd = open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        return;
    }
    const auto count = write(fd, bytes.data(), bytes.size());
    close(fd);
    if (count != static_cast<ssize_t>(bytes.size()) || rename(temporary.c_str(), path.c_str()) != 0) {
        unlink(temporary.c_str());
    }
}

struct Graph {
    std::shared_ptr<ov::Model> model;
    std::map<std::string, ov::CompiledModel> compiled;
    std::map<std::string, ov::PartialShape> shapes;
};

void infer(ov::Core& core, Graph& graph, const Json& request) {
    const auto device = request.at("device").get<std::string>();
    if (device != "GPU" && device != "NPU" && device != "CPU") {
        throw std::runtime_error("invalid device");
    }

    std::map<std::string, ov::Tensor> inputs;
    std::map<std::string, ov::PartialShape> shapes;
    const auto& descriptors = request.at("inputs");
    if (!descriptors.is_array() || descriptors.empty() || descriptors.size() > 8) {
        throw std::runtime_error("invalid input count");
    }
    for (const auto& descriptor : descriptors) {
        auto name = descriptor.at("name").get<std::string>();
        const auto shape = descriptor.at("shape").get<ov::Shape>();
        const auto type = descriptor.at("type").get<std::string>();
        if (shape.empty() || shape.size() > 6 || (type != "f32" && type != "i64" && type != "i32")) {
            throw std::runtime_error("invalid ONNX input tensor");
        }
        const auto element = ov::element::Type(type);
        size_t bytes = element.size();
        for (auto dimension : shape) {
            if (dimension == 0 || dimension > max_tensor_bytes / bytes) {
                throw std::runtime_error("ONNX input tensor too large");
            }
            bytes *= dimension;
        }
        ov::Tensor tensor(element, shape);
        receive(tensor.data(), bytes);
        shapes.emplace(name, shape);
        inputs.emplace(std::move(name), std::move(tensor));
    }

    try {
        if (graph.shapes != shapes) {
            graph.compiled.clear();
            graph.shapes = shapes;
        }
        auto compiled = graph.compiled.find(device);
        if (compiled == graph.compiled.end()) {
            require_host_cores(device);
            auto fixed = graph.model->clone();
            fixed->reshape(shapes);
            compiled = graph.compiled.emplace(device, core.compile_model(fixed, device)).first;
        }
        auto run = compiled->second.create_infer_request();
        for (auto& [name, tensor] : inputs) {
            run.set_tensor(name, tensor);
        }
        run.infer();
        auto header = Json::array();
        std::vector<ov::Tensor> outputs;
        size_t output_bytes = 0;
        for (const auto& output : request.at("outputs")) {
            auto tensor = run.get_tensor(output.get<std::string>());
            output_bytes += tensor.get_byte_size();
            if (tensor.get_element_type() != ov::element::f32 || output_bytes > max_tensor_bytes) {
                throw std::runtime_error("unsupported ONNX output");
            }
            header.push_back(tensor.get_shape());
            outputs.push_back(std::move(tensor));
        }
        send({{"shapes", header}});
        for (const auto& tensor : outputs) {
            std::cout.write(static_cast<const char*>(tensor.data()),
                            static_cast<std::streamsize>(tensor.get_byte_size()));
        }
    } catch (const std::exception& error) {
        std::cerr << "enzimos-openvino: " << device << " ONNX: " << error.what() << '\n';
        send({{"unsupported", true}});
    }
    std::cout.flush();
}

} // namespace

int serve_onnx(pid_t parent) {
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != parent) {
        return EXIT_FAILURE;
    }
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    ov::Core core;
    core.set_property("CPU", ov::inference_num_threads(cpu_threads));
    std::vector<Graph> graphs;
    std::string header;
    while (std::getline(std::cin, header)) {
        if (header.size() > 16 * 1024) {
            throw std::runtime_error("ONNX header too large");
        }
        const auto request = Json::parse(header);
        if (request.contains("load")) {
            const auto length = request.at("load").get<size_t>();
            if (length == 0 || length > max_model_bytes || graphs.size() >= 2) {
                throw std::runtime_error("ONNX model too large");
            }
            std::string bytes(length, '\0');
            receive(bytes.data(), bytes.size());
            graphs.push_back({core.read_model(bytes, ov::Tensor()), {}, {}});
            const auto id = graphs.size() - 1;
            send({{"loaded", id}, {"receipt", load_receipt(id)}});
            std::cout.flush();
        } else if (request.contains("save")) {
            const auto id = request.at("graph").get<size_t>();
            if (id >= graphs.size()) {
                throw std::runtime_error("invalid ONNX graph index");
            }
            save_receipt(id, request.at("save"));
            send({{"stored", true}});
            std::cout.flush();
        } else if (request.contains("retain")) {
            auto& cache = graphs.at(request.at("graph").get<size_t>()).compiled;
            const auto device = request.at("retain").get<std::string>();
            for (auto entry = cache.begin(); entry != cache.end();) {
                if (entry->first == device) {
                    ++entry;
                } else {
                    entry = cache.erase(entry);
                }
            }
        } else {
            infer(core, graphs.at(request.at("graph").get<size_t>()), request);
        }
    }
    return EXIT_SUCCESS;
}
