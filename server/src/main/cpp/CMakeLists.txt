cmake_minimum_required(VERSION 3.22.1)
project(audioshare_audio CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 手机端的低延迟输出（AAudio）。编译成一个小的动态库，服务端运行时解压加载，
# 所以手机上不需要安装任何应用。
add_library(audioshare_audio SHARED
  audioshare_audio.cpp)

target_compile_options(audioshare_audio PRIVATE -Wall -Wextra)

# AAudio 是 Android 的低延迟输出接口，从 API 26 开始提供。
target_link_libraries(audioshare_audio PRIVATE log aaudio)
