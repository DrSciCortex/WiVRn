find_program(WIVRN_CSC csc.exe PATHS "$ENV{SystemRoot}/Microsoft.NET/Framework64/v4.0.30319" REQUIRED)
set(dashboard_exe "${CMAKE_BINARY_DIR}/server/wivrn-dashboard.exe")
set(dashboard_icon "${CMAKE_CURRENT_SOURCE_DIR}/../../images/wivrn.ico")
file(TO_NATIVE_PATH "${dashboard_exe}" dashboard_output)
add_custom_command(OUTPUT "${dashboard_exe}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/server"
    COMMAND "${WIVRN_CSC}" /nologo /target:winexe /optimize+ /utf8output
        /reference:System.Windows.Forms.dll /reference:System.Drawing.dll /reference:System.Web.Extensions.dll
        "/win32icon:${dashboard_icon}" "/out:${dashboard_output}" Dashboard.cs AppLibrary.cs
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    DEPENDS Dashboard.cs AppLibrary.cs "${dashboard_icon}" VERBATIM)
add_custom_target(wivrn-dashboard ALL DEPENDS "${dashboard_exe}")
install(PROGRAMS "${dashboard_exe}" DESTINATION bin)
