// The part of Bazel's C++ runfiles library (tools/cpp/runfiles/runfiles.h) that gVisor's
// test/util/test_util_runfiles.cc uses, provided by the gVisor bridge (tests/external/README.md,
// "Adaptation"). The bridge lays the build out as the runfiles tree: a runfile "_main/<path>" is
// $RUNFILES_DIR/<path> (TEST_SRCDIR when RUNFILES_DIR is unset).
#ifndef VMIA_EXTERNAL_GVISOR_RUNFILES_H_
#define VMIA_EXTERNAL_GVISOR_RUNFILES_H_

#include <cstdlib>
#include <string>

namespace bazel {
namespace tools {
namespace cpp {
namespace runfiles {

class Runfiles {
 public:
  static Runfiles* CreateForTest(std::string* error) {
    const char* root = std::getenv("RUNFILES_DIR");
    if (root == nullptr || *root == '\0') root = std::getenv("TEST_SRCDIR");
    if (root == nullptr || *root == '\0') {
      if (error != nullptr) *error = "neither RUNFILES_DIR nor TEST_SRCDIR is set";
      return nullptr;
    }
    return new Runfiles(root);
  }

  static Runfiles* Create(const std::string&, std::string* error) {
    return CreateForTest(error);
  }

  std::string Rlocation(const std::string& path) const {
    if (path.empty() || path[0] == '/') return path;
    const std::string workspace = "_main/";
    std::string relative = path.compare(0, workspace.size(), workspace) == 0
                               ? path.substr(workspace.size())
                               : path;
    return root_ + "/" + relative;
  }

 private:
  explicit Runfiles(std::string root) : root_(std::move(root)) {}
  std::string root_;
};

}  // namespace runfiles
}  // namespace cpp
}  // namespace tools
}  // namespace bazel

#endif  // VMIA_EXTERNAL_GVISOR_RUNFILES_H_
