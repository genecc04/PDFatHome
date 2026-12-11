# PDF@home

**Version 1.4.0**

A desktop PDF reader and editor for Windows, built with C++, Qt 6, MuPDF and Tesseract.
MuPDF handles PDF loading, rendering, search and editing; Qt provides the user
interface; Tesseract reads the text on scanned pages (OCR) so it can be edited.
Everything happens on your computer: your files are never uploaded. The app only opens
web links embedded in a PDF in your default browser after you confirm.

## Features

**Reading**
- Open PDFs, including password-protected files; navigate pages, zoom, search, browse bookmarks,
  and print
- Select and copy text; customize panels and window layout

**Page editing**
- Rotate, reorder, extract, insert, or delete pages; undo and redo edits
- Save changes or a copy, and create a losslessly optimized PDF
- Undo and redo stay available after saving (up to 20 steps or 1 GB)
- Redact selected content in a separate copy
- Export pages as PNG or SVG

**Editing existing text**
- Reconstruct mode lets you change the wording, font, size, color, or position of page
  text, using OCR (Tesseract) on scanned pages
- Edits stay a preview until you apply them or save

**Marking up and filling out**
- Fill PDF forms; add and edit text, highlights, drawings, and images
- Create form fields (text, checkbox, dropdown, list box, radio button, signature) with the
  Form field tool; move, resize, rename, and style them in Select mode
- Edit several fields of the same type at once; Reset form restores defaults
- Dropdowns and list boxes: editable options, optional default, single or multiple selection
- Radio buttons: linked by group name, even across pages
- Sign with a visual E-signature (type, draw, upload) or a certificate (digital signature)
- Move, resize, crop, or delete added images and signatures
- Tool options are in the Tools pane on the right

**Security**
- Set or remove AES-256 passwords; digitally sign with an RSA certificate
- Review PDF links before opening them in your browser

## Download

Get PDF@home from the [Microsoft Store](https://apps.microsoft.com/detail/9P25R3SQG4VP?hl=en-us&gl=PH&ocid=pdpshare).

Or get either file from the
[Releases page](https://github.com/genecc04/PDFatHome/releases):

- **`PDFhome-Setup-1.4.0.exe`** (installer): run it and follow the prompts. It adds a Start
  menu entry and an uninstaller.
- **`PDFhome-windows.zip`** (portable): unzip it anywhere and run `PDF@home.exe`. No
  installation is needed.

Both contain the same program and license files. Windows SmartScreen may warn about
an unrecognized publisher because the files are not code-signed; choose **More info >
Run anyway** if you trust the download.

**Keep all the files in the portable folder together.** `PDF@home.exe` needs the Qt
libraries that come with it and does not run on its own. OCR of scanned pages
needs the `tessdata` folder next to the exe; without it the app still works, but only
on pages that have their own text. The release packaging also
deploys the MSVC runtime alongside the application. If you build or repackage the app
without those runtime files, install the
[Microsoft Visual C++ Redistributable (x64)](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist).

Uninstalling removes the program files. Settings, saved e-signatures, and the local
diagnostic log stored in your user profile are not part of the installation. See
[PRIVACY.md](PRIVACY.md) for what the app stores on your device.

## Keyboard shortcuts

| Action | Shortcut |
|---|---|
| Open / Save / Save As | Ctrl+O / Ctrl+S / Ctrl+Shift+S |
| Print | Ctrl+P |
| Undo / Redo | Ctrl+Z / Ctrl+Y |
| Find | Ctrl+F |
| Next / previous search match | F3 / Shift+F3 |
| Show or hide the Pages panel / Bookmarks panel | F4 / Ctrl+B |
| Copy selected text / Select all text | Ctrl+C / Ctrl+A |
| Rotate left / right | Ctrl+L / Ctrl+R |
| Highlight text | Ctrl+H |
| Add text | Ctrl+T |
| Draw | Ctrl+D |
| Mark redaction areas | Ctrl+Shift+R |
| Add image | Ctrl+I |
| Zoom | Ctrl + mouse wheel |
| Cancel what you are placing | Esc |
| Finish editing a text box | Ctrl+Enter |
| Bold / italic / underline while editing text | Ctrl+B / Ctrl+I / Ctrl+U |

The Tools panel always starts hidden and opens when you select a tool. It closes again
when no tool is active, unless you opened it yourself from the View menu.
| Nudge text in reconstruct mode (Shift for bigger steps) | Alt + arrow keys |

## Known limitations

- **Some PDF form field types may not be supported.** Read-only fields cannot be edited.
- Creating and editing the layout of form fields works only on fields created by
  PDF@home. Imported text fields, checkboxes, and dropdowns can be filled; imported
  signature fields, radio groups, and list boxes can be filled but not structurally edited.
  Linked fields, fields with actions or calculations, and XFA forms are not supported.
  Renaming a field does not update scripts that refer to its old name.
- Dropdown options can be edited only on standalone, non-editable, unsorted dropdowns with
  unique, non-empty export values.
- List boxes may not work correctly in other PDF readers. In Microsoft Edge's PDF viewer,
  a changed selection can be saved while the old highlight remains visible.
- Signature fields may not work in all PDF readers. A visual E-sign hides the field in
  other readers while leaving the mark visible; it is not a digital signature.
- **White-out only covers.** The text under it is still in the file and can be searched
  and copied. Don't use it to hide anything sensitive.
- **Redaction applies only to marked page content in the new copy.** It does not scrub
  metadata, attachments, bookmarks, form values, or unmarked content. Check the output
  before sharing it.
- **Digital signatures use an RSA certificate in a PFX/P12 file.** A self-signed
  certificate (minimum 12-character password) can be created in the app, but recipients may
  see it as untrusted. Keep the `.p12` file and password safe. There is no trusted
  timestamp or trust-chain check, and editing a signed PDF can invalidate its signature.
- Use **View > Verify digital signatures** to check integrity and detect changes since
  signing. Use a trusted PDF reader to assess certificate trust.
- Text boxes and form fields use only Helvetica, Times, and Courier. Styling a field
  replaces its existing font or checkbox appearance. Reconstruct mode uses the PDF's own
  font if it is installed as an embeddable TrueType font (Windows only), otherwise the
  matching standard font.
- Reconstruct mode writes Windows-1252 characters only; others (Cyrillic, Greek, CJK...)
  become "?".
- On scanned pages, reconstruct mode covers old text with a flat color estimated from the
  scan, which can look patchy over photos or gradients. On pages with their own text, the
  old letters and underlines are removed; unusual underlines or nearby artwork can be
  affected.
- OCR supports English only, and accuracy depends on the scan. Very large pages may be
  processed below 300 DPI.
- Scanned PDFs still have no selectable or searchable text; OCR runs only in reconstruct
  mode.
- Inserting pages from a password-protected PDF is not supported.
- When a page is deleted, bookmarks to it keep their titles and children but lose
  their destinations. Bookmarks to retained pages continue to follow those pages.
- Reordered or extracted files lose their accessibility tagging.
- Built and tested on Windows with MSVC only.

## Building from source

Requirements: CMake 3.21+, a C++17 compiler (developed with MSVC), Qt 6 Widgets,
and [vcpkg](https://github.com/microsoft/vcpkg).
The development build was tested with Qt 6.8.0 for MSVC 2022 and MuPDF 1.26.10
and Tesseract from vcpkg. QMake reports version 3.1 with that Qt installation; this project uses
CMake to configure and build.

Install MuPDF, OpenSSL and Tesseract with vcpkg (Tesseract brings in Leptonica and the
image libraries it needs):

```
vcpkg install libmupdf openssl tesseract --triplet=x64-windows-static-md --host-triplet=x64-windows-static-md
```

For OCR, put the language data in a `tessdata` folder at the top of the repository
(`eng.traineddata` from the
[tessdata_fast](https://github.com/tesseract-ocr/tessdata_fast) repository, or from the
full tessdata one). CMake copies that folder next to the program after every build.
Without it the build still succeeds (CMake prints a warning) and reconstruct mode still
works on pages that have their own text, but scanned pages cannot be recognized.

Then configure and build, adjusting the paths to your machine:

```
cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake -DVCPKG_TARGET_TRIPLET=x64-windows-static-md -DCMAKE_PREFIX_PATH="C:/Qt/6.8.0/msvc2022_64;C:/vcpkg/installed/x64-windows-static-md"
cmake --build build --config Debug
```

To run the form-field smoke tests, configure `tests/form-fields` with the same toolchain,
triplet and Qt prefix as above, build it, then run `form_test.exe` and
`form_view_test.exe` with Qt's `bin` directory on `PATH` and
`QT_QPA_PLATFORM=offscreen`.

### Project layout

- `src/app`: application entry point and main-window workflows
- `src/pdf`: PDF editing backend
- `src/ui`: document view, panels, dialogs, and UI helpers
- `src/core`: shared application logic such as edit history
- `modules/pdf-reconstruction`: finds the text on a page (its own text layer, or OCR
  with Tesseract), groups it into paragraphs, and lays out edited text; built as a
  static library
- `resources`: application icons and Qt/Windows resource files
- `tessdata`: OCR language data, copied next to the program after each build
- `scripts`: development and packaging scripts

### Packaging a release

Releases are built by [GitHub Actions](.github/workflows/ci.yml). Pushing a tag such as
`v1.4.0` builds in Release mode, stages the program with the Qt and MSVC runtimes, the
OCR language data, the README, and the license materials (including the copyright file
of every vcpkg library in the build), and publishes `PDFhome-Setup-1.4.0.exe` (an
[Inno Setup](https://jrsoftware.org/isinfo.php) installer, see
[installer/PDFhome.iss](installer/PDFhome.iss)) and `PDFhome-windows.zip` (portable) on
the Releases page. Keep the tag and the `VERSION` in `CMakeLists.txt` in sync; the
version shown in **Help > About** comes from `CMakeLists.txt`. The workflow also builds
`PDFhome.msix` and keeps it as a workflow artifact for upload to Partner Center; it is
not attached to the Release.

The application icon is embedded in the executable; the installer uses
`resources/pdfappicon.ico`, and MSIX uses the images in `packaging/msix/Assets`.
These assets are derived from the `pdf@home-Appicon*` artwork in `resources`.

To build a ZIP locally instead:

```
powershell -ExecutionPolicy Bypass -File .\scripts\package.ps1
```

This builds in Release mode and creates `dist/PDF@home-windows.zip`. If needed, pass
`-QtRoot` and `-BuildDir` to match your machine.

Both packages are runtime archives, not complete license-compliance packages: nothing
creates the source or build materials that may be required for the statically linked
MuPDF build. Review [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and complete its
release checklist before publishing. The installer must install the same `LICENSE`,
`THIRD_PARTY_NOTICES.md`, and `licenses` folder as the ZIP, and must leave the Qt DLLs
as separate files. Each release should link to the exact tagged source commit, so the
corresponding source for the AGPL-licensed components is available.

## Reporting problems

Found a bug? Please open an
[issue](https://github.com/genecc04/PDFatHome/issues) and say which
Windows version you use and what you were doing. If you can share a PDF that shows the
problem, that helps a lot.

## License

This project is licensed under the **GNU Affero General Public License v3.0**.
See [LICENSE](LICENSE). Copyright (C) 2026 genecc04.

It uses [Qt](https://www.qt.io) (LGPL-3.0), [MuPDF](https://mupdf.com)
(AGPL-3.0, Artifex Software, Inc.), and
[Tesseract](https://github.com/tesseract-ocr/tesseract) (Apache-2.0), among other
libraries. The known dependency
inventory and available license texts are documented in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and the [licenses](licenses/)
folder.