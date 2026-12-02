# Based on the vcpkg kubazip 0.2.6 port at c82f74667287d3dc386bce81e44964370c91a289 (see LICENSE).
vcpkg_check_linkage(ONLY_STATIC_LIBRARY)

vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO kuba--/zip
    # Pin the v0.2.6 commit: the tag archive no longer matches the registry checksum.
    REF 3292c5812d88c108bda14d5fe819c9205842748f
    SHA512 0b5d75bd770bf5436fb3ff1467bfa65eaf8d31abfd806d1c2d4bb97ded9ba9f7f5e41e4b93bc9dcc7e2a5247639aa2a05677c600d7625976a16edc71510e73f2
    PATCHES fix_targets.patch
)

vcpkg_cmake_configure(SOURCE_PATH "${SOURCE_PATH}")
vcpkg_cmake_install()
vcpkg_cmake_config_fixup(CONFIG_PATH lib/cmake/kubazip)
file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")

vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/UNLICENSE")
