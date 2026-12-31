// SPDX-License-Identifier: GPL-3.0-or-later
// dotnet run --project tests/MotionPhoto -- <empty scratch folder> [real still files...]
using System.Buffers.Binary;
using System.Text;
using Yaiv.App;
using Windows.Media.Editing;
using Windows.Storage;
using Windows.Media.MediaProperties;

static void Check(bool value, string what)
{
    if (!value) throw new InvalidDataException(what);
}
static byte[] Box(string type, byte[] bytes)
{
    byte[] box = new byte[8 + bytes.Length];
    BinaryPrimitives.WriteInt32BigEndian(box, box.Length);
    Encoding.ASCII.GetBytes(type).CopyTo(box, 4);
    bytes.CopyTo(box, 8);
    return box;
}

string dir = Path.GetFullPath(args[0]);
if (Directory.Exists(dir)) throw new InvalidOperationException("Use a new scratch directory");
Directory.CreateDirectory(dir);
var token = CancellationToken.None;
const string uuid = "99999999-8888-7777-6666-555555555555";
byte[] mock = [..Box("ftyp", "isom0000"u8.ToArray()), ..Box("mdat", [1,2,3]),
    ..Box("moov", Encoding.ASCII.GetBytes("trak vide com.apple.quicktime.content.identifier " + uuid +
        " com.apple.quicktime.still-image-time"))];
async Task Test(string name, byte[] data, bool found, int length = 0)
{
    string path = Path.Combine(dir, name);
    File.WriteAllBytes(path, data);
    var result = await MotionSource.FindAsync(path, token);
    Check((result != null) == found, name);
    if (result == null || length == 0) return;
    Check(result.Length == length, "length " + name);
    string[] outputs = await Task.WhenAll(Enumerable.Range(0, 3).Select(_ =>
        result.MaterializeAsync(dir, false, null, token)));
    Check(outputs.Distinct().Count() == 1 && File.ReadAllBytes(outputs[0]).AsSpan().SequenceEqual(
        data.AsSpan((int)result.Offset, length)), "extraction " + name);
}
byte[] jpeg = [255,216,.. new byte[64],255,217];
byte[] heif = Box("ftyp", "heic0000"u8.ToArray());
await Test("honor.jpg", [..jpeg, ..mock, .."LIVE_000123"u8], true, mock.Length);
await Test("huawei.heic", [..heif, ..mock, .."LIVE_000123"u8], true, mock.Length);
await Test("modern.avif", [..heif, ..Box("mpvd", mock)], true, mock.Length);
await Test("xiaomi.jpg", [255,216,..Encoding.ASCII.GetBytes($"GCamera:MicroVideoOffset='{mock.Length}'"), ..mock], true, mock.Length);
byte[] vivo = [..mock, ..Box("uuid", "vivoMediaExtInfo{}"u8.ToArray())];
await Test("vivo.jpg", [255,216,..Encoding.ASCII.GetBytes($"VCamera:MediaDataOffset='{vivo.Length}'"),..vivo], true, vivo.Length);
byte[] vivoTag = Encoding.ASCII.GetBytes("\"com.android.camera.livephoto\":\"" + uuid + "\"");
File.WriteAllBytes(Path.Combine(dir, "dual.mp4"), [..mock, ..Box("uuid", vivoTag)]);
await Test("dual.jpg", [..jpeg, ..vivoTag], true);
vivoTag[^2] = (byte)'7';
await Test("dual.jpg", [..jpeg, ..vivoTag], false);
await Test("fake.jpg", [..jpeg,..mock[..^9],.."LIVE_"u8], false);
await Test("normal.jpg", jpeg, false);
await Test("bad.png", [..jpeg, ..mock], false);
File.WriteAllBytes(Path.Combine(dir, "pair.MOV"), mock);
await Test("pair.jpg", [..jpeg, .."ContentIdentifier"u8, ..Encoding.ASCII.GetBytes(uuid)], true);
await Test("pair.jpg", [..jpeg, .."ContentIdentifier"u8, ..Encoding.ASCII.GetBytes(Guid.NewGuid().ToString())], false);
using var cancelled = new CancellationTokenSource();
cancelled.Cancel();
try { await MotionSource.FindAsync(Path.Combine(dir, "normal.jpg"), cancelled.Token); throw new Exception("not cancelled"); }
catch (OperationCanceledException) { }
Console.WriteLine("PASS synthetic structures, offsets, cache, invalid files, pairing, cancellation");
int failed = 0;
foreach (string path in args.Skip(1))
{
    try
    {
        var source = await MotionSource.FindAsync(Path.GetFullPath(path), token) ?? throw new Exception("not detected");
        string file = await source.MaterializeAsync(dir, false, null, token);
        var clip = await MediaClip.CreateFromFileAsync(await StorageFile.GetFileFromPathAsync(file));
        var props = clip.GetVideoEncodingProperties();
        var composition = new MediaComposition();
        composition.Clips.Add(clip);
        using var thumb = await composition.GetThumbnailAsync(clip.OriginalDuration / 2, 160, 0, VideoFramePrecision.NearestFrame);
        Check(thumb.Size > 0, "empty");
        Console.WriteLine($"PASS {Path.GetFileName(path)} {source.Offset} {source.Length} {props.Subtype} {props.Width}x{props.Height} {clip.OriginalDuration.TotalSeconds:F2}s");
        if (Environment.GetEnvironmentVariable("YAIV_TEST_EFFECTS") == "1")
        {
            var still = await LivePhoto.RenderLongExposureAsync(file, token, new Progress<int>()) ?? throw new Exception("exposure");
            string bounce = await source.MaterializeAsync(dir, true, (input, output, ct) => LivePhoto.RenderBounceAsync(input, output, ct), token);
            var rendered = await MediaClip.CreateFromFileAsync(await StorageFile.GetFileFromPathAsync(bounce));
            Check(rendered.OriginalDuration > clip.OriginalDuration, "bounce");
            Console.WriteLine($"PASS exposure {still.Width}x{still.Height}, bounce {rendered.OriginalDuration.TotalSeconds:F2}s");
        }
    }
    catch (Exception e) { Console.WriteLine($"FAIL {Path.GetFileName(path)} {e.Message} {e.HResult:x}"); failed++; }
}
return failed;
