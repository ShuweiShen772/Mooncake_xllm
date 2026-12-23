set(ETCD_GO_ENV)
string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" ETCD_TARGET_ARCH)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux"
   AND ETCD_TARGET_ARCH MATCHES "^(aarch64|arm64)$"
   AND (USE_ASCEND
        OR USE_ASCEND_DIRECT
        OR USE_ASCEND_HETEROGENEOUS))
  set(ETCD_GO_EXPERIMENTS $ENV{GOEXPERIMENT} norandomizedheapbase64)
  list(JOIN ETCD_GO_EXPERIMENTS "," ETCD_GO_EXPERIMENTS)
  set(ETCD_GO_ENV "GOEXPERIMENT=${ETCD_GO_EXPERIMENTS}")
  message(
    STATUS
      "Using a non-randomized Go heap base for etcd to avoid Ascend SVM conflicts"
  )
endif()

add_custom_command(
  OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/libetcd_wrapper.so
  COMMAND go mod tidy
  COMMAND ${CMAKE_COMMAND} -E env ${ETCD_GO_ENV} go build -buildmode=c-shared -o
          ${CMAKE_CURRENT_BINARY_DIR}/libetcd_wrapper.so etcd_wrapper.go
  COMMAND
    ${CMAKE_COMMAND} -E copy_if_different
    ${CMAKE_CURRENT_BINARY_DIR}/libetcd_wrapper.h ${CMAKE_CURRENT_SOURCE_DIR}
  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
  COMMENT "Building Go shared library"
  DEPENDS etcd_wrapper.go go.mod go.sum build.sh ${CMAKE_CURRENT_LIST_FILE}
  VERBATIM)

set(ETCD_WRAPPER_INCLUDE ${CMAKE_CURRENT_BINARY_DIR}/libetcd_wrapper.h)
set(ETCD_WRAPPER_LIB ${CMAKE_CURRENT_BINARY_DIR}/libetcd_wrapper.so)

add_custom_target(build_etcd_wrapper DEPENDS ${ETCD_WRAPPER_LIB})

if(BUILD_UNIT_TESTS)
  if(ETCD_GO_ENV)
    add_test(NAME etcd_wrapper_ascend_svm_test COMMAND go version -m
                                                       ${ETCD_WRAPPER_LIB})
    set_tests_properties(
      etcd_wrapper_ascend_svm_test
      PROPERTIES PASS_REGULAR_EXPRESSION
                 "GOEXPERIMENT=([^\r\n]*,)?norandomizedheapbase64[\r\n]")
  endif()

  add_test(
    NAME etcd_wrapper_go_test
    COMMAND ${CMAKE_COMMAND} -E env ${ETCD_GO_ENV} go test ./...
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

  find_program(ETCD_TEST_EXECUTABLE NAMES etcd)
  if(ETCD_TEST_EXECUTABLE)
    add_test(
      NAME etcd_wrapper_tls_integration_test
      COMMAND
        ${CMAKE_COMMAND} -E env "MOONCAKE_TEST_ETCD=${ETCD_TEST_EXECUTABLE}"
        "MOONCAKE_TEST_ETCD_WRAPPER=${ETCD_WRAPPER_LIB}" ${PYTHON_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/test_etcd_tls.py -v)
    set_tests_properties(etcd_wrapper_tls_integration_test
                         PROPERTIES TIMEOUT 180 PROCESSORS 2)
  else()
    message(
      STATUS "etcd binary not found; etcd TLS integration test unavailable")
  endif()
endif()

install(FILES ${ETCD_WRAPPER_LIB} DESTINATION lib)
