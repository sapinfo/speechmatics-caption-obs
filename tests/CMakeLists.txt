# 통합 시험 (ENABLE_TESTS=ON일 때만). 실행: ctest --test-dir <빌드 폴더> -C RelWithDebInfo -j 10
add_executable(plugin_test plugin_test.cpp "${CMAKE_SOURCE_DIR}/src/plugin-main.cpp")
target_compile_options(plugin_test PRIVATE "SHELL:-include \"${CMAKE_CURRENT_SOURCE_DIR}/test_url.h\"")
target_link_libraries(plugin_test PRIVATE plugin-support OBS::libobs ixwebsocket nlohmann_json::nlohmann_json)
if(APPLE)
  target_link_libraries(
    plugin_test
    PRIVATE "$<LINK_LIBRARY:FRAMEWORK,Security.framework>" "$<LINK_LIBRARY:FRAMEWORK,CoreFoundation.framework>"
  )
  # libobs와 mbedTLS는 설치된 OBS의 것을 쓴다. 서명 팀이 달라 hardened runtime으로는 로드되지 않는다
  set_target_properties(
    plugin_test
    PROPERTIES
      XCODE_ATTRIBUTE_LD_RUNPATH_SEARCH_PATHS "/Applications/OBS.app/Contents/Frameworks"
      XCODE_ATTRIBUTE_ENABLE_HARDENED_RUNTIME NO
  )
endif()

file(STRINGS plugin_test.cpp _test_lines REGEX "^\tTEST\\(")
foreach(_line IN LISTS _test_lines)
  string(REGEX REPLACE "^\tTEST\\(([a-z_]+)\\).*" "\\1" _name "${_line}")
  add_test(NAME ${_name} COMMAND plugin_test ${_name})
  set_tests_properties(${_name} PROPERTIES TIMEOUT 60)
endforeach()
