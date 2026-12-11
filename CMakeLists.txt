cmake_minimum_required(VERSION 3.21)
project(PdfApp VERSION 1.4.0 LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

find_package(Qt6 REQUIRED COMPONENTS Widgets PrintSupport)
find_package(unofficial-libmupdf CONFIG REQUIRED)
find_package(OpenSSL REQUIRED COMPONENTS Crypto)

# Text reconstruction (text layer + OCR); finds Tesseract itself.
add_subdirectory(modules/pdf-reconstruction)

add_executable(PdfApp WIN32
    src/app/AnnotationFonts.h
    src/app/main.cpp
    src/app/MainWindow.cpp
    src/app/MainWindow.h
    src/app/MainWindowDocument.cpp
    src/app/MainWindowEditing.cpp
    src/app/MainWindowPrinting.cpp
    src/app/MainWindowReconstruction.cpp
    src/app/MainWindowUi.cpp
    src/core/DocumentSource.h
    src/core/EditHistory.cpp
    src/core/EditHistory.h
    src/core/Geometry.h
    src/pdf/MuPdfPageProvider.cpp
    src/pdf/MuPdfPageProvider.h
    src/pdf/MuPdfRenderCache.cpp
    src/pdf/MuPdfRenderCache.h
    src/pdf/PdfEditor.cpp
    src/pdf/PdfEditor.h
    src/pdf/PdfSigning.cpp
    src/pdf/PdfTextReplace.cpp
    src/pdf/RenderDocumentBytesCache.h
    src/ui/BookmarkPane.cpp
    src/ui/BookmarkPane.h
    src/ui/ColorMenuButton.cpp
    src/ui/ColorMenuButton.h
    src/ui/PageRangeDialog.cpp
    src/ui/PageRangeDialog.h
    src/ui/PageView.cpp
    src/ui/PageView.h
    src/ui/RasterStore.h
    src/ui/ReconstructionController.cpp
    src/ui/ReconstructionController.h
    src/ui/ReconstructionOverlay.cpp
    src/ui/ReconstructionOverlay.h
    src/ui/SearchPane.cpp
    src/ui/SearchPane.h
    src/ui/SearchResultModel.cpp
    src/ui/SearchResultModel.h
    src/ui/ThumbnailModel.cpp
    src/ui/ThumbnailModel.h
    src/ui/ThumbnailPane.cpp
    src/ui/ThumbnailPane.h
    resources/app_resources.qrc
    resources/pdfappicon.rc
    src/pdf/SystemFonts.h
    src/pdf/SystemFonts.cpp
    src/ui/ListTextEdit.h
)

target_include_directories(PdfApp PRIVATE
    src/app
    src/core
    src/pdf
    src/ui
)

set_target_properties(PdfApp PROPERTIES OUTPUT_NAME "PDF@home")
target_compile_definitions(PdfApp PRIVATE APP_VERSION="${PROJECT_VERSION}")

target_link_libraries(PdfApp PRIVATE
    Qt6::Widgets
    Qt6::PrintSupport
    unofficial::libmupdf::libmupdf
    OpenSSL::Crypto
    PdfReconstruction
)

if(EXISTS "${CMAKE_SOURCE_DIR}/tessdata")
    add_custom_command(TARGET PdfApp POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_SOURCE_DIR}/tessdata"
            "$<TARGET_FILE_DIR:PdfApp>/tessdata"
    )
else()
    message(WARNING "tessdata/ not found: OCR of scanned pages will be unavailable.")
endif()