project(test.mapget.integration CXX)

set(MAPGET_PICK_PORTS_PY "${CMAKE_CURRENT_LIST_DIR}/detect-ports-and-prepare-config-yaml.py")
set(MAPGET_RUN_WITH_PORTS "${CMAKE_CURRENT_LIST_DIR}/run-with-ports.bash")
set(MAPGET_NDSMATH_PYTHON_DIR "${CMAKE_CURRENT_LIST_DIR}/../../../ndslive-math/python")
find_package(Python3 COMPONENTS Interpreter REQUIRED)

add_test(
  NAME test-cli-bind-before-datasources
  COMMAND
    "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_LIST_DIR}/test-bind-before-datasources.py"
    "$<TARGET_FILE:mapget>")
set_tests_properties(test-cli-bind-before-datasources PROPERTIES LABELS integration)

add_test(
  NAME test-cli-tile-ttl
  COMMAND
    "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_LIST_DIR}/test-tile-ttl.py"
    "$<TARGET_FILE:mapget>")
set_tests_properties(test-cli-tile-ttl PROPERTIES LABELS integration TIMEOUT 120)

# Reuse the isolated Python test environment; MCP dependencies are never installed in our wheel.
if(MAPGET_WITH_MCP)
  add_wheel_test(test-native-mcp
    WORKING_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
    COMMANDS
      -f "python -m pip install -r ${CMAKE_CURRENT_LIST_DIR}/mcp-requirements.txt"
      -f "python ${CMAKE_CURRENT_LIST_DIR}/test-native-mcp.py $<TARGET_FILE:mapget>")
  # On Intel macOS the SDK's cryptography dependency can require a source build.
  # Bound setup separately so it cannot consume the protocol suite's runtime budget.
  set_tests_properties(test-native-mcp PROPERTIES
    LABELS integration
    TIMEOUT 600
    TIMEOUT_AFTER_MATCH "240;Starting native MCP protocol tests")

  add_test(NAME test-mcp-help-packaging
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/test-mcp-help-packaging.py"
      "${CMAKE_CURRENT_LIST_DIR}/../..")
  set_tests_properties(test-mcp-help-packaging PROPERTIES LABELS integration TIMEOUT 60)
endif()

add_test(
  NAME test-location-wof
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/test-location-wof.py" "$<TARGET_FILE:mapget>" "${plazs_SOURCE_DIR}/tests/data/places.sqlite")
set_tests_properties(test-location-wof PROPERTIES LABELS integration TIMEOUT 120)

# add_wheel_test installs the selected local wheel with --no-deps. Ask pip to
# satisfy that installed distribution's requirements, using the sibling math
# checkout when available. No test needs a second list of runtime dependencies.
set(MAPGET_INSTALL_WHEEL_DEPS -f "python -m pip install mapget==${MAPGET_VERSION}")
if (EXISTS "${MAPGET_NDSMATH_PYTHON_DIR}/pyproject.toml")
  set(MAPGET_INSTALL_WHEEL_DEPS -f
    "python ${CMAKE_CURRENT_LIST_DIR}/install-test-wheel-deps.py mapget==${MAPGET_VERSION} ${MAPGET_NDSMATH_PYTHON_DIR}")
endif()

add_wheel_test(test-local-example
  WORKING_DIRECTORY
    "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
  COMMANDS
    # As a base case, test fully local service example
    # that does not require networking
    -f "./cpp-sample-local-service")

add_wheel_test(test-python-bindings-smoke
  WORKING_DIRECTORY
    "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
  COMMANDS
    ${MAPGET_INSTALL_WHEEL_DEPS}
    -f "python ${CMAKE_CURRENT_LIST_DIR}/python-bindings-smoke.py")

if(MAPGET_WITH_MCP)
  add_wheel_test(test-python-mcp-help-smoke
    WORKING_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
    COMMANDS ${MAPGET_INSTALL_WHEEL_DEPS}
      -f "python ${CMAKE_CURRENT_LIST_DIR}/python-mcp-help-smoke.py")
  set_tests_properties(test-python-mcp-help-smoke PROPERTIES TIMEOUT 120)
endif()

add_wheel_test(test-python-schema2-smoke
  WORKING_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
  COMMANDS ${MAPGET_INSTALL_WHEEL_DEPS}
    -f "python ${CMAKE_CURRENT_LIST_DIR}/python-schema2-smoke.py")
set_tests_properties(test-python-schema2-smoke PROPERTIES TIMEOUT 120)

add_wheel_test(test-python-object-datasource-example
  WORKING_DIRECTORY
    "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
  COMMANDS
    ${MAPGET_INSTALL_WHEEL_DEPS}
    -f "python ${CMAKE_CURRENT_LIST_DIR}/python-object-datasource-example.py $<TARGET_FILE:mapget>")
set_tests_properties(test-python-object-datasource-example PROPERTIES TIMEOUT 120)

add_wheel_test(test-python-http-stream-close
  WORKING_DIRECTORY
    "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
  COMMANDS
    ${MAPGET_INSTALL_WHEEL_DEPS}
    -f "python ${CMAKE_CURRENT_LIST_DIR}/python-http-stream-close.py $<TARGET_FILE:mapget>")
set_tests_properties(test-python-http-stream-close PROPERTIES TIMEOUT 180)

if (TARGET mapget-location-database)
  add_wheel_test(test-python-location-database-smoke
    WORKING_DIRECTORY
      "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
    COMMANDS
      ${MAPGET_INSTALL_WHEEL_DEPS}
      -f "python ${CMAKE_CURRENT_LIST_DIR}/python-location-database-smoke.py")
endif()

if (NOT WITH_COVERAGE)
  # Python wheels currently don't play well with gcov.
  message(STATUS "WITH_COVERAGE: ${WITH_COVERAGE}: Enabling wheel-based integration test.")
  add_wheel_test(test-cli-cpp
    WORKING_DIRECTORY
      "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
    COMMANDS
      ${MAPGET_INSTALL_WHEEL_DEPS}

      # Pick ports at test runtime (reduces CI flakiness vs. hard-coded ports)
      -f "python ${MAPGET_PICK_PORTS_PY} --out-dir .integration/test-cli-cpp"

      # Run Python datasource
      -b "bash ${MAPGET_RUN_WITH_PORTS} .integration/test-cli-cpp/ports.env python ${CMAKE_CURRENT_LIST_DIR}/../../examples/python/datasource.py $DATASOURCE_PY_PORT"

      # Run C++ datasource
      -b "bash ${MAPGET_RUN_WITH_PORTS} .integration/test-cli-cpp/ports.env ./cpp-sample-http-datasource $DATASOURCE_CPP_PORT"

      # Run service
      -b "bash ${MAPGET_RUN_WITH_PORTS} .integration/test-cli-cpp/ports.env ./mapget --log-level trace serve --host 127.0.0.1 --wait-ms 5000 -p $MAPGET_SERVER_PORT -d 127.0.0.1:$DATASOURCE_CPP_PORT -d 127.0.0.1:$DATASOURCE_PY_PORT"

      # Request from cpp datasource
      -f "bash ${MAPGET_RUN_WITH_PORTS} .integration/test-cli-cpp/ports.env ./mapget --log-level trace fetch -s 127.0.0.1:$MAPGET_SERVER_PORT -m Tropico -l WayLayer -t 65536"

      # Request from py datasource
      -f "bash ${MAPGET_RUN_WITH_PORTS} .integration/test-cli-cpp/ports.env ./mapget --log-level trace fetch -s 127.0.0.1:$MAPGET_SERVER_PORT -m TestMap -l WayLayer -t 65536"
    )
endif ()

if (NOT WITH_COVERAGE)
  add_wheel_test(test-cli-datasource-exe
    WORKING_DIRECTORY
      "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
    COMMANDS
      ${MAPGET_INSTALL_WHEEL_DEPS}

      # Pick ports at test runtime (reduces CI flakiness vs. hard-coded ports)
      -f "python ${MAPGET_PICK_PORTS_PY} --out-dir .integration/test-cli-datasource-exe"

      # Run service with auto-launched python datasource
      -b "bash ${MAPGET_RUN_WITH_PORTS} .integration/test-cli-datasource-exe/ports.env ${CMAKE_CURRENT_LIST_DIR}/mapget-exec-datasource.bash $MAPGET_SERVER_PORT"

      # Request from py datasource
      -f "bash ${MAPGET_RUN_WITH_PORTS} .integration/test-cli-datasource-exe/ports.env ./mapget --log-level trace fetch -s 127.0.0.1:$MAPGET_SERVER_PORT -m TestMap -l WayLayer -t 65536"
    )
endif ()

if (NOT WITH_COVERAGE)
  # Python wheels currently don't play well with gcov.
  add_wheel_test(test-cli-python
    WORKING_DIRECTORY
      "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
    COMMANDS
      ${MAPGET_INSTALL_WHEEL_DEPS}

      # Pick ports at test runtime (reduces CI flakiness vs. hard-coded ports)
      -f "python ${MAPGET_PICK_PORTS_PY} --out-dir .integration/test-cli-python"

      # Run Python datasource
      -b "bash ${MAPGET_RUN_WITH_PORTS} .integration/test-cli-python/ports.env python ${CMAKE_CURRENT_LIST_DIR}/../../examples/python/datasource.py $DATASOURCE_PY_PORT"

      # Run C++ datasource
      -b "bash ${MAPGET_RUN_WITH_PORTS} .integration/test-cli-python/ports.env ./cpp-sample-http-datasource $DATASOURCE_CPP_PORT"

      # Run service
      -b "bash ${MAPGET_RUN_WITH_PORTS} .integration/test-cli-python/ports.env python -m mapget --log-level trace serve -p $MAPGET_SERVER_PORT -d 127.0.0.1:$DATASOURCE_CPP_PORT -d 127.0.0.1:$DATASOURCE_PY_PORT"

      # Request from py datasource
      -f "bash ${MAPGET_RUN_WITH_PORTS} .integration/test-cli-python/ports.env python -m mapget --log-level trace fetch -s 127.0.0.1:$MAPGET_SERVER_PORT -m TestMap -l WayLayer -t 65536"
    )
endif()

if (NOT WITH_COVERAGE)
  # Python wheels currently don't play well with gcov.
  add_wheel_test(test-config-cpp
    WORKING_DIRECTORY
      "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
    COMMANDS
      ${MAPGET_INSTALL_WHEEL_DEPS}

      # Pick ports + write config YAMLs at test runtime.
      -f "python ${MAPGET_PICK_PORTS_PY} --out-dir .integration/test-config-cpp"

      # Run Python datasource
      -b "bash ${MAPGET_RUN_WITH_PORTS} .integration/test-config-cpp/ports.env python ${CMAKE_CURRENT_LIST_DIR}/../../examples/python/datasource.py $DATASOURCE_PY_PORT"

      # Run C++ datasource
      -b "bash ${MAPGET_RUN_WITH_PORTS} .integration/test-config-cpp/ports.env ./cpp-sample-http-datasource $DATASOURCE_CPP_PORT"

      # Run service
      -b "./mapget --config .integration/test-config-cpp/sample-service.yaml serve"

      # Request from py datasource
      -f "./mapget --config .integration/test-config-cpp/sample-second-datasource.yaml fetch"

      # Request from cpp datasource
      -f "./mapget --config .integration/test-config-cpp/sample-first-datasource.yaml fetch"
    )
endif ()

if (NOT WITH_COVERAGE)
  # Python wheels currently don't play well with gcov.
  add_wheel_test(test-config-py
    WORKING_DIRECTORY
      "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
    COMMANDS
      ${MAPGET_INSTALL_WHEEL_DEPS}

      # Pick ports + write config YAMLs at test runtime.
      -f "python ${MAPGET_PICK_PORTS_PY} --out-dir .integration/test-config-py"

      # Run Python datasource
      -b "bash ${MAPGET_RUN_WITH_PORTS} .integration/test-config-py/ports.env python ${CMAKE_CURRENT_LIST_DIR}/../../examples/python/datasource.py $DATASOURCE_PY_PORT"

      # Run C++ datasource
      -b "bash ${MAPGET_RUN_WITH_PORTS} .integration/test-config-py/ports.env ./cpp-sample-http-datasource $DATASOURCE_CPP_PORT"

      # Run service
      -b "python -m mapget --config .integration/test-config-py/sample-service.yaml serve"

      # Request from py datasource
      -f "python -m mapget --config .integration/test-config-py/sample-second-datasource.yaml fetch"

      # Request from cpp datasource
      -f "python -m mapget --config .integration/test-config-py/sample-first-datasource.yaml fetch"
  )
  set_tests_properties(
    test-cli-cpp test-cli-datasource-exe test-cli-python test-config-cpp test-config-py
    PROPERTIES TIMEOUT 240)
endif ()
