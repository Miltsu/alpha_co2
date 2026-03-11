# Distributed under the OSI-approved BSD 3-Clause License.  See accompanying
# file Copyright.txt or https://cmake.org/licensing for details.

cmake_minimum_required(VERSION 3.5)

# If CMAKE_DISABLE_SOURCE_CHANGES is set to true and the source directory is an
# existing directory in our source tree, calling file(MAKE_DIRECTORY) on it
# would cause a fatal error, even though it would be a no-op.
if(NOT EXISTS "/Users/juote/RP2040_FreeRTOS-based_Greenhouse_CO2_Controller_project/cmake-build-helpp/_deps/picotool-src/enc_bootloader")
  file(MAKE_DIRECTORY "/Users/juote/RP2040_FreeRTOS-based_Greenhouse_CO2_Controller_project/cmake-build-helpp/_deps/picotool-src/enc_bootloader")
endif()
file(MAKE_DIRECTORY
  "/Users/juote/RP2040_FreeRTOS-based_Greenhouse_CO2_Controller_project/cmake-build-helpp/_deps/picotool-build/enc_bootloader"
  "/Users/juote/RP2040_FreeRTOS-based_Greenhouse_CO2_Controller_project/cmake-build-helpp/_deps/picotool-build/enc_bootloader"
  "/Users/juote/RP2040_FreeRTOS-based_Greenhouse_CO2_Controller_project/cmake-build-helpp/_deps/picotool-build/enc_bootloader/tmp"
  "/Users/juote/RP2040_FreeRTOS-based_Greenhouse_CO2_Controller_project/cmake-build-helpp/_deps/picotool-build/enc_bootloader/src/enc_bootloader-stamp"
  "/Users/juote/RP2040_FreeRTOS-based_Greenhouse_CO2_Controller_project/cmake-build-helpp/_deps/picotool-build/enc_bootloader/src"
  "/Users/juote/RP2040_FreeRTOS-based_Greenhouse_CO2_Controller_project/cmake-build-helpp/_deps/picotool-build/enc_bootloader/src/enc_bootloader-stamp"
)

set(configSubDirs )
foreach(subDir IN LISTS configSubDirs)
    file(MAKE_DIRECTORY "/Users/juote/RP2040_FreeRTOS-based_Greenhouse_CO2_Controller_project/cmake-build-helpp/_deps/picotool-build/enc_bootloader/src/enc_bootloader-stamp/${subDir}")
endforeach()
if(cfgdir)
  file(MAKE_DIRECTORY "/Users/juote/RP2040_FreeRTOS-based_Greenhouse_CO2_Controller_project/cmake-build-helpp/_deps/picotool-build/enc_bootloader/src/enc_bootloader-stamp${cfgdir}") # cfgdir has leading slash
endif()
