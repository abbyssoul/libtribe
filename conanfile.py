"""Conan 2 recipe for libtribe.

This recipe builds the package from the sources in this repository. It is used for local development
(`conan install .`) and for CI (`conan create .`). Dependencies that are not released yet must be exported
to the Conan cache first: see ci/export-deps.sh.
"""
import os
import re

from conan import ConanFile
from conan.errors import ConanInvalidConfiguration
from conan.tools.build import can_run, check_min_cppstd
from conan.tools.cmake import CMake, CMakeDeps, CMakeToolchain, cmake_layout
from conan.tools.files import copy
from conan.tools.scm import Git, Version

required_conan_version = ">=2.0"


class LibtribeConan(ConanFile):
    name = "libtribe"
    description = "Sans-IO C++23 library for partial-view SWIM group membership and failure detection"
    license = "Apache-2.0"
    url = "https://github.com/abbyssoul/libtribe"
    homepage = "https://github.com/abbyssoul/libtribe"
    topics = ("swim", "gossip", "membership", "distributed", "sans-io", "c++")

    package_type = "library"
    settings = "os", "arch", "compiler", "build_type"
    options = {
        "shared": [True, False],
        "fPIC": [True, False],
    }
    default_options = {
        "shared": False,
        "fPIC": True,
    }

    exports_sources = (
        "CMakeLists.txt", "LICENSE", "libtribe.pc.in",
        "cmake/*", "include/*", "src/*", "test/*", "examples/*",
    )

    @property
    def _min_cppstd(self):
        return 23

    @property
    def _compilers_minimum_version(self):
        return {
            "gcc": "13",
            "clang": "16",
            "apple-clang": "15",
            "msvc": "193",
        }

    @property
    def _with_tests(self):
        return not self.conf.get("tools.build:skip_test", default=False, check_type=bool)

    def set_version(self):
        # Release builds pass --version explicitly. Otherwise derive it from the closest git tag.
        if self.version:
            return
        try:
            git = Git(self, self.recipe_folder)
            describe = git.run("describe --tags --always").lstrip("v")
        except Exception:
            self.version = "0.1.0"
            return
        if not re.match(r"\d+\.", describe):
            # No release tag yet: `git describe` printed just the commit hash.
            count = git.run("rev-list --count HEAD")
            describe = f"0.1.0-{count}-g{describe}"
        # `git describe` appends -<commits since tag>-g<hash>. Join those with a dot so that Conan compares the
        # commit count as a number: as one string, 1.0-9-gabc would sort after 1.0-14-gdef.
        self.version = re.sub(r"-(\d+)-g([0-9a-f]+)$", r"-\1.g\2", describe)

    def config_options(self):
        if self.settings.os == "Windows":
            del self.options.fPIC

    def configure(self):
        if self.options.shared:
            self.options.rm_safe("fPIC")
            if self.settings.os == "Windows":
                # A DLL with its own copy of libsolace would register its error messages where no one else finds them.
                self.options["libsolace"].shared = True

    def layout(self):
        cmake_layout(self)

    def requirements(self):
        self.requires("libsolace/[>=0.5.1 <1, include_prerelease]", transitive_headers=True, transitive_libs=True)
        self.requires("libtextparse/[>=0.1 <1, include_prerelease]")

    def validate(self):
        check_min_cppstd(self, self._min_cppstd)

        minimum_version = self._compilers_minimum_version.get(str(self.settings.compiler), False)
        if minimum_version and Version(self.settings.compiler.version) < minimum_version:
            raise ConanInvalidConfiguration(
                f"{self.ref} requires C++{self._min_cppstd}, which your compiler does not support."
            )

    def build_requirements(self):
        if self._with_tests:
            self.test_requires("gtest/1.18.0")
            self.test_requires("libclime/[>=0.6 <1, include_prerelease]")
            self.test_requires("libkvic/[>=0.1 <1, include_prerelease]")
            self.test_requires("liblogq/[>=0.1 <1, include_prerelease]")
            self.test_requires("libmetriq/[>=0.1 <1, include_prerelease]")
            self.test_requires("asio/1.38.2")

    def generate(self):
        tc = CMakeToolchain(self)
        tc.cache_variables["TRIBE_VERSION"] = str(self.version)
        tc.variables["TRIBE_VERSION"] = str(self.version)
        tc.cache_variables["PKG_CONFIG"] = False
        tc.cache_variables["TRIBE_BUILD_TESTS"] = self._with_tests
        tc.variables["TRIBE_BUILD_TESTS"] = self._with_tests
        tc.cache_variables["TRIBE_BUILD_EXAMPLES"] = self._with_tests
        tc.variables["TRIBE_BUILD_EXAMPLES"] = self._with_tests
        tc.generate()

        CMakeDeps(self).generate()

    def build(self):
        cmake = CMake(self)
        cmake.configure()
        cmake.build()

        if self._with_tests and can_run(self):
            cmake.build(target="test_tribe")
            cmake.ctest(cli_args=["--output-on-failure", "--timeout", "300"])

    def package(self):
        cmake = CMake(self)
        cmake.install()
        copy(self, "LICENSE", dst=os.path.join(self.package_folder, "licenses"), src=self.source_folder)

    def package_info(self):
        self.cpp_info.set_property("cmake_file_name", "libtribe")
        self.cpp_info.set_property("cmake_target_name", "libtribe::libtribe")
        self.cpp_info.set_property("pkg_config_name", "libtribe")
        self.cpp_info.libs = ["tribe"]
