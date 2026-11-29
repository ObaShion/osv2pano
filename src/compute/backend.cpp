// Backend selection.
#include <stdexcept>

#include "compute/backend.hpp"

namespace osv {

std::unique_ptr<Backend> make_backend(const std::string& name) {
    if (name == "cpu") return make_cpu_backend();
#ifdef OSV2PANO_WITH_CUDA
    if (name.rfind("cuda", 0) == 0) {
        int dev = name.size() > 5 ? std::stoi(name.substr(5)) : 0;
        return make_cuda_backend(dev);
    }
#endif
#ifdef OSV2PANO_WITH_METAL
    if (name == "metal" || name == "mps") return make_metal_backend();
#endif
    if (name == "auto") {
#ifdef OSV2PANO_WITH_CUDA
        try {
            return make_cuda_backend(0);
        } catch (const std::exception&) {
        }
#endif
#ifdef OSV2PANO_WITH_METAL
        try {
            return make_metal_backend();
        } catch (const std::exception&) {
        }
#endif
        return make_cpu_backend();
    }
    throw std::runtime_error("backend not available in this build: " + name);
}

std::vector<std::string> available_backends() {
    std::vector<std::string> v;
#ifdef OSV2PANO_WITH_CUDA
    v.push_back("cuda");
#endif
#ifdef OSV2PANO_WITH_METAL
    v.push_back("metal");
#endif
    v.push_back("cpu");
    return v;
}

}  // namespace osv
