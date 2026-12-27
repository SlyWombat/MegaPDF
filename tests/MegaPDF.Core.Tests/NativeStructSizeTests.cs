using System.Runtime.InteropServices;
using MegaPDF.Core.Editing;
using MegaPDF.Core.Engine;
using MegaPDF.Core.Engine.Core;
using Xunit;

namespace MegaPDF.Core.Tests;

/// <summary>
/// #887: every managed struct the core writes into, against the size of its C twin in
/// core/megapdf_core.h. The core copies the whole C struct through the pointer, so a mirror one
/// field short is written past its end on every call and nothing says so: RedactionCounts was,
/// from the day <c>attachments</c> was added, on each desktop redaction. A field added to the
/// header fails here until it is added to the mirror too.
/// </summary>
public class NativeStructSizeTests
{
    [Fact]
    public void EveryStructTheCoreWritesIntoIsAsLongAsItsCTwin()
    {
        void Is<T>(int bytes) where T : struct =>
            Assert.True(bytes == Marshal.SizeOf<T>(), $"{typeof(T).Name}: {Marshal.SizeOf<T>()} bytes, the core writes {bytes}");

        Is<CoreNative.Rect>(4 * sizeof(double));
        Is<CoreNative.TextRun>(56);
        Is<CoreNative.FormField>(40);
        Is<CoreNative.Stamp>(40);
        Is<CoreNative.ObjectRect>(40);
        Is<CoreNative.RedactionArea>(40);
        Is<CoreNative.RedactOptions>(4 * sizeof(int));
        Is<CoreNative.RedactionRefusal>(40);
        Is<CoreNative.RedactionApplied>(72);
        Is<CoreNative.RedactionCounts>(21 * sizeof(int));
        Is<CoreNative.DetachedPart>(2 * sizeof(int));
        Is<CoreNative.megapdf_signature>(36);
        Is<CoreNative.megapdf_security>(4 * sizeof(int));
        Is<CoreNative.ImageInfo>(40);
        Is<CoreNative.megapdf_layout_verdict>(32);
        Is<CoreNative.Block>(64);
        Is<CoreNative.Span>(64);
        Is<CoreNative.WriteOptions>(5 * sizeof(int));
    }

    [Fact]
    public void TheRedactionSummaryNamesWhatWasNeverOnThePage()
    {
        static string Say(RedactionCounts counts) => RedactionSummary.Removed(
            counts, (kind, n) => $"{n} {kind}", kind => $"one {kind}", "nothing");

        // #887 for the attachment, #822 for the form's hidden copy; after everything on the page.
        Assert.Equal("5 Characters, one Attachments, one FormCopy",
                     Say(default(RedactionCounts) with { Characters = 5, Attachments = 1, XfaForms = 1 }));
        Assert.Equal("2 Attachments", Say(default(RedactionCounts) with { Attachments = 2 }));
        Assert.Equal("nothing", Say(default));
    }
}
