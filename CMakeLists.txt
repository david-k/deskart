cmake_minimum_required(VERSION 3.15...4.0)

find_package(PkgConfig REQUIRED)
pkg_check_modules(Xcb xcb IMPORTED_TARGET)
pkg_check_modules(XcbXInput xcb-xinput IMPORTED_TARGET)
pkg_check_modules(XcbRender xcb-render IMPORTED_TARGET)
pkg_check_modules(Cairo cairo IMPORTED_TARGET)
pkg_check_modules(Pango pango IMPORTED_TARGET)
pkg_check_modules(PangoCairo pangocairo IMPORTED_TARGET)

project(deskart)
	add_executable(deskart
		src/main.cpp
		src/xcb.cpp
	)
	set_target_properties(deskart PROPERTIES
		CXX_STANDARD 23
	)
	target_compile_options(deskart PRIVATE
		-Wall -Wextra -Wpedantic
	)
	target_include_directories(deskart PRIVATE
		./
	)
	target_link_libraries(deskart
		PkgConfig::Xcb
		PkgConfig::XcbXInput
		PkgConfig::XcbRender
		PkgConfig::Cairo
		PkgConfig::Pango
		PkgConfig::PangoCairo
	)
