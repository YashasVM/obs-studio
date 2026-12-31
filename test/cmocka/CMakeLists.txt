project(obs-cmocka)

find_package(CMocka CONFIG REQUIRED)

# Serializer test
add_executable(test_serializer test_serializer.c)
target_include_directories(test_serializer PRIVATE ${CMOCKA_INCLUDE_DIR})
target_link_libraries(test_serializer PRIVATE OBS::libobs ${CMOCKA_LIBRARIES})
add_test(test_serializer ${CMAKE_CURRENT_BINARY_DIR}/test_serializer)

# darray test
add_executable(test_darray test_darray.c)
target_include_directories(test_darray PRIVATE ${CMOCKA_INCLUDE_DIR})
target_link_libraries(test_darray PRIVATE OBS::libobs ${CMOCKA_LIBRARIES})

add_test(test_darray ${CMAKE_CURRENT_BINARY_DIR}/test_darray)

# bitstream test
add_executable(test_bitstream test_bitstream.c)
target_include_directories(test_bitstream PRIVATE ${CMOCKA_INCLUDE_DIR})
target_link_libraries(test_bitstream PRIVATE OBS::libobs ${CMOCKA_LIBRARIES})

add_test(test_bitstream ${CMAKE_CURRENT_BINARY_DIR}/test_bitstream)

# OS path test
add_executable(test_os_path test_os_path.c)
target_include_directories(test_os_path PRIVATE ${CMOCKA_INCLUDE_DIR})
target_link_libraries(test_os_path PRIVATE OBS::libobs ${CMOCKA_LIBRARIES})

add_test(test_os_path ${CMAKE_CURRENT_BINARY_DIR}/test_os_path)

if(OS_LINUX)
  find_package(X11 REQUIRED)
  find_package(FFmpeg 6.1 QUIET COMPONENTS avutil)
  add_executable(test_async_gpu_frame test_async_gpu_frame.c)
  target_include_directories(test_async_gpu_frame PRIVATE ${CMOCKA_INCLUDE_DIR})
  target_link_libraries(test_async_gpu_frame PRIVATE OBS::libobs X11::X11 ${CMOCKA_LIBRARIES})
  if(TARGET FFmpeg::avutil)
    target_link_libraries(test_async_gpu_frame PRIVATE FFmpeg::avutil)
    target_compile_definitions(test_async_gpu_frame PRIVATE HAVE_FFMPEG_AVUTIL)
  endif()
  add_test(test_async_gpu_frame ${CMAKE_CURRENT_BINARY_DIR}/test_async_gpu_frame)
endif()
