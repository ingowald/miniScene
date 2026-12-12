# ======================================================================== #
# Copyright 2026-2026 Ingo Wald                                            #
#                                                                          #
# Licensed under the Apache License, Version 2.0 (the "License");          #
# you may not use this file except in compliance with the License.         #
# You may obtain a copy of the License at                                  #
#                                                                          #
#     http://www.apache.org/licenses/LICENSE-2.0                           #
#                                                                          #
# Unless required by applicable law or agreed to in writing, software      #
# distributed under the License is distributed on an "AS IS" BASIS,        #
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. #
# See the License for the specific language governing permissions and      #
# limitations under the License.                                           #
# ======================================================================== #

# ------------------------------------------------------------------
# python bindings; enable with MINI_BUILD_PYTHON, or use `pip install .`
# ------------------------------------------------------------------
set(PYBIND11_FINDPYTHON ON)
if (NOT (TARGET pybind11::module))
  add_subdirectory(${PROJECT_SOURCE_DIR}/3rdParty/pybind11
    ${CMAKE_CURRENT_BINARY_DIR}/pybind11 EXCLUDE_FROM_ALL)
endif()

# gets linked into a shared library
set_target_properties(miniScene_import_obj PROPERTIES POSITION_INDEPENDENT_CODE ON)

pybind11_add_module(miniScene_python bindings.cpp)
target_compile_features(miniScene_python PRIVATE cxx_std_17)
target_link_libraries(miniScene_python PRIVATE miniScene miniScene_import_obj)

# assemble a complete package in <build>/python, so one can use this
# without installing by adding that directory to PYTHONPATH
set(MINI_PYTHON_DIR ${CMAKE_BINARY_DIR}/python/miniscene)
set_target_properties(miniScene_python PROPERTIES
  OUTPUT_NAME _core
  LIBRARY_OUTPUT_DIRECTORY $<1:${MINI_PYTHON_DIR}>
  )
configure_file(miniscene/__init__.py ${MINI_PYTHON_DIR}/__init__.py COPYONLY)

# used by `pip install`; see pyproject.toml
install(TARGETS miniScene_python
  LIBRARY DESTINATION miniscene COMPONENT python)
