; SPDX-License-Identifier: GPL-3.0-or-later
#define public ProviderId ""
#define public ProviderFile ""
#define public ProviderProgId ""
#define public ProviderFamily ""
#define public ProviderName ""
#define public CheckMachineClasses ""
#define public CheckBindings ""
#define public CheckLocalClasses ""
#sub RegisterThumbnail
#expr CheckLocalClasses = CheckLocalClasses + "if not ValidClass(HKCU64, '" + ProviderId + "', '" + ProviderFamily + "', ExpandConstant('{app}\shell'), '" + ProviderFile + "') then Exit;" + NewLine
#expr CheckBindings = CheckBindings + "if not ValidBinding('" + ProviderId + "', '" + ProviderProgId + "') then Exit;" + NewLine
#expr CheckMachineClasses = CheckMachineClasses + "if not ValidClass(HKLM64, '" + ProviderId + "', '" + ProviderFamily + "', Folder, '') then Exit;" + NewLine
Root: {#ProviderRoot}; Subkey: "Software\Classes\CLSID\{{{#ProviderId}}"; ValueType: string; ValueData: "{#ProviderName}"; Flags: uninsdeletekey; {#ProviderCheck}
Root: {#ProviderRoot}; Subkey: "Software\Classes\CLSID\{{{#ProviderId}}\InprocServer32"; ValueType: string; ValueData: "{#ProviderDir}\{#ProviderFile}"; {#ProviderCheck}
Root: {#ProviderRoot}; Subkey: "Software\Classes\CLSID\{{{#ProviderId}}\InprocServer32"; ValueType: string; ValueName: "ThreadingModel"; ValueData: "Apartment"; {#ProviderCheck}
#ifdef SharedThumbnailSetup
Root: HKLM64; Subkey: "{#SharedKey}\Servers"; ValueType: string; ValueName: "{#ProviderId}"; ValueData: "{#ProviderFile}"; {#ProviderCheck}
#else
Root: HKA; Subkey: "Software\Classes\{#ProviderProgId}\ShellEx\{{{#ThumbnailProviderIid}}"; ValueType: string; ValueData: "{{{#ProviderId}}"; Flags: uninsdeletekey; Tasks: assoc; Check: not IsArm64
#endif
#endsub

; Attach handlers to Yaiv's own ProgIDs. Skip unsupported ARM64 Explorer.
#expr ProviderId = JpegThumbnailClsid, ProviderFile = JpegThumbnailFileName, ProviderProgId = "Yaiv.Image.JPEG", ProviderName = "Yaiv JPEG Thumbnail Provider", ProviderFamily = "Jpeg"
#expr RegisterThumbnail

#sub RegisterAstroRawThumbnail
#expr ProviderId = AstroRawClsid(AstroRawIndex), ProviderFile = AstroRawThumbnailFileName, ProviderProgId = AstroRawProgId(AstroRawIndex), ProviderName = "Yaiv Astronomy and RAW Thumbnail Provider", ProviderFamily = "AstroRaw"
#expr RegisterThumbnail
#endsub
#for {AstroRawIndex = 0; AstroRawIndex < DimOf(AstroRawTypes); AstroRawIndex++} RegisterAstroRawThumbnail

#sub RegisterAvifWebpThumbnail
#expr ProviderId = AvifWebpClsid(AvifWebpIndex), ProviderFile = AvifWebpThumbnailFileName, ProviderProgId = AvifWebpProgId(AvifWebpIndex), ProviderName = "Yaiv AVIF and WebP Thumbnail Provider", ProviderFamily = "AvifWebp"
#expr RegisterThumbnail
#endsub
#for {AvifWebpIndex = 0; AvifWebpIndex < DimOf(AvifWebpTypes); AvifWebpIndex++} RegisterAvifWebpThumbnail

#expr ProviderId = PngThumbnailClsid, ProviderFile = PngThumbnailFileName, ProviderProgId = "Yaiv.Image.PNG", ProviderName = "Yaiv PNG Thumbnail Provider", ProviderFamily = "Png"
#expr RegisterThumbnail

#expr ProviderId = TiffThumbnailClsid, ProviderFile = TiffThumbnailFileName, ProviderProgId = "Yaiv.Image.TIFF", ProviderName = "Yaiv TIFF Thumbnail Provider", ProviderFamily = "Tiff"
#expr RegisterThumbnail

#sub RegisterPhotoshopThumbnail
#expr ProviderId = PhotoshopClsid(PhotoshopIndex), ProviderFile = PhotoshopThumbnailFileName, ProviderProgId = PhotoshopProgId(PhotoshopIndex), ProviderName = "Yaiv Photoshop Thumbnail Provider", ProviderFamily = "Photoshop"
#expr RegisterThumbnail
#endsub
#for {PhotoshopIndex = 0; PhotoshopIndex < DimOf(PhotoshopTypes); PhotoshopIndex++} RegisterPhotoshopThumbnail

#sub RegisterExtendedThumbnail
#expr ProviderId = ExtendedClsid(ExtendedIndex), ProviderFile = ExtendedThumbnailFileName, ProviderProgId = ExtendedProgId(ExtendedIndex), ProviderName = "Yaiv Extended Thumbnail Provider", ProviderFamily = "Extended"
#expr RegisterThumbnail
#endsub
#for {ExtendedIndex = 0; ExtendedIndex < DimOf(ExtendedTypes); ExtendedIndex++} RegisterExtendedThumbnail
