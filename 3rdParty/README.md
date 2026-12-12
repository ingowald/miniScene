# Third-party code

- `pybind11/`: [pybind11](https://github.com/pybind/pybind11) v3.0.1, BSD-style
  license (see `pybind11/LICENSE`). Unmodified, but reduced to what is needed for
  building (`include/`, `tools/`, `CMakeLists.txt`). Only used for the Python
  bindings, ie, if `MINI_BUILD_PYTHON` is enabled.
