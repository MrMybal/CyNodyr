# A consumer of the *installed* CyNodyr package, exactly as Cyngine, CyOrbe or Cyphys would use it:
#   cmake -S tests/package -B build/package -DCMAKE_PREFIX_PATH="<cynodyr install>;<cyskalyr install>;<cysokl install>"
# CyTransport comes from CyNodyr's own prefix, installed with it.
cmake_minimum_required(VERSION 3.24)
project(CyNodyrPackageCheck LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(CyNodyr CONFIG REQUIRED)
# The application chooses the transport backend; CyNodyr itself only needs the contract.
find_package(CyTransport CONFIG REQUIRED COMPONENTS Loopback)
message(STATUS "CyNodyr ${CyNodyr_VERSION} from ${CyNodyr_DIR}")
message(STATUS "CyTransport ${CyTransport_VERSION} from ${CyTransport_DIR}")

add_executable(CyNodyrPackageCheck main.cpp)
target_link_libraries(CyNodyrPackageCheck PRIVATE CyNodyr::CyNodyr CyTransport::Loopback)
