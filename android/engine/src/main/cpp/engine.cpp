// JNI shim over the shared engine core. Thin by design: marshalling only, no
// policy. Behaviour mirrors the desktop reference (src/MegaPDF.Core) — see SDD §6.2
// for the cross-platform contracts.
//
// Every contract lives in core/ (#105–#112): bytes go in, opaque handles come
// out, coordinates come back in crop space, and nothing here calls PDFium. The
// Document and Page structs wrap the core's handles for the Kotlin side.
//
// Threading: the core serialises its own calls; the Kotlin PdfEngine dispatcher
// keeps multi-call sequences (count, then fill) on one thread.

#include <jni.h>
#include <android/bitmap.h>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>


#include "megapdf_core.h"  // the shared policy core (#33)

namespace {

struct Document {
    megapdf_document* core = nullptr;
};

struct Page {
    megapdf_page* core = nullptr;
    Document* owner = nullptr;
};


// Bridges the core's save callback to a java.io.OutputStream.
struct StreamWriter {
    JNIEnv* env;
    jobject stream;
    jmethodID write;
    bool failed;
};

int WriteToStream(void* context, const void* data, size_t size) {
    auto* w = static_cast<StreamWriter*>(context);
    if (w->failed) return 0;
    if (size == 0) return 1;
    JNIEnv* env = w->env;
    jbyteArray buf = env->NewByteArray(static_cast<jsize>(size));
    if (buf == nullptr) { w->failed = true; return 0; }
    env->SetByteArrayRegion(buf, 0, static_cast<jsize>(size),
                            reinterpret_cast<const jbyte*>(data));
    env->CallVoidMethod(w->stream, w->write, buf, 0, static_cast<jint>(size));
    env->DeleteLocalRef(buf);
    if (env->ExceptionCheck()) {
        // Leave the exception pending; Kotlin sees it when nativeSave returns.
        w->failed = true;
        return 0;
    }
    return 1;
}

// Bridges the core's shrink callbacks to a com.megapdf.engine.ShrinkCallbacks (#593). Unlike
// WriteToStream, a thrown exception must not stay pending: the core goes on to make more JNI
// calls through these thunks, and a JNI call with an exception pending aborts the app.
struct ShrinkBridge {
    JNIEnv* env;
    jobject callbacks;
    jmethodID encode;
    jmethodID progress;
};

int ShrinkEncode(void* context, const unsigned char* bgra, int width, int height, double quality,
                 unsigned char** out_jpeg, size_t* out_length) {
    auto* b = static_cast<ShrinkBridge*>(context);
    JNIEnv* env = b->env;
    const size_t count = static_cast<size_t>(width) * static_cast<size_t>(height);
    // ARGB_8888 is not BGRA: build ARGB ints, alpha forced opaque, or red and blue swap.
    std::vector<jint> argb(count);
    for (size_t i = 0; i < count; i++) {
        const unsigned char* px = bgra + i * 4;
        argb[i] = static_cast<jint>((0xFFu << 24) | (static_cast<unsigned>(px[2]) << 16) |
                                    (static_cast<unsigned>(px[1]) << 8) | static_cast<unsigned>(px[0]));
    }
    jintArray pixels = env->NewIntArray(static_cast<jsize>(count));
    if (pixels == nullptr) { env->ExceptionClear(); return 0; }
    env->SetIntArrayRegion(pixels, 0, static_cast<jsize>(count), argb.data());
    auto* jpeg = static_cast<jbyteArray>(env->CallObjectMethod(
        b->callbacks, b->encode, pixels, static_cast<jint>(width), static_cast<jint>(height),
        static_cast<jint>(std::lround(quality * 100))));
    env->DeleteLocalRef(pixels);
    if (env->ExceptionCheck()) {
        // A failed encode skips that picture; it does not end the run.
        env->ExceptionClear();
        if (jpeg != nullptr) env->DeleteLocalRef(jpeg);
        return 0;
    }
    if (jpeg == nullptr) return 0;
    const jsize length = env->GetArrayLength(jpeg);
    auto* bytes = length > 0 ? static_cast<unsigned char*>(std::malloc(static_cast<size_t>(length))) : nullptr;
    if (bytes != nullptr) env->GetByteArrayRegion(jpeg, 0, length, reinterpret_cast<jbyte*>(bytes));
    env->DeleteLocalRef(jpeg);
    if (bytes == nullptr) return 0;
    *out_jpeg = bytes;
    *out_length = static_cast<size_t>(length);
    return 1;
}

void ShrinkRelease(void*, unsigned char* jpeg) { std::free(jpeg); }

void ShrinkProgress(void* context, int done, int total) {
    auto* b = static_cast<ShrinkBridge*>(context);
    b->env->CallVoidMethod(b->callbacks, b->progress, static_cast<jint>(done), static_cast<jint>(total));
    if (b->env->ExceptionCheck()) b->env->ExceptionClear();
}

}  // namespace

extern "C" {

JNIEXPORT void JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeInit(JNIEnv*, jobject) {
    // Nothing to do: the core initialises PDFium on its first open (#105).
}

JNIEXPORT jlong JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeOpen(JNIEnv* env, jobject, jbyteArray bytes,
                                                jbyteArray passwordUtf8) {
    // The core copies the bytes, so the JNI array is only borrowed for the call. The
    // password arrives as NUL-terminated UTF-8 bytes, like the security saves' (#131,
    // ADR-004 decision 9): GetStringUTFChars gives modified UTF-8, which writes characters
    // outside the BMP differently from the UTF-8 a security handler hashes.
    const jsize len = env->GetArrayLength(bytes);
    jbyte* data = env->GetByteArrayElements(bytes, nullptr);
    jbyte* pw = passwordUtf8 != nullptr ? env->GetByteArrayElements(passwordUtf8, nullptr) : nullptr;
    megapdf_document* core = megapdf_open(data, static_cast<size_t>(len), reinterpret_cast<const char*>(pw));
    if (pw != nullptr) env->ReleaseByteArrayElements(passwordUtf8, pw, JNI_ABORT);
    env->ReleaseByteArrayElements(bytes, data, JNI_ABORT);
    if (core == nullptr) return 0;

    auto* d = new Document();
    d->core = core;
    return reinterpret_cast<jlong>(d);
}

// Opens bytes with the credentials `like` was opened with (#132): a protected document's
// saved copy is still protected, so reading it back needs the same password.
JNIEXPORT jlong JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeOpenLike(JNIEnv* env, jobject, jlong like, jbyteArray bytes) {
    const jsize len = env->GetArrayLength(bytes);
    jbyte* data = env->GetByteArrayElements(bytes, nullptr);
    megapdf_document* core =
        megapdf_open_like(reinterpret_cast<Document*>(like)->core, data, static_cast<size_t>(len));
    env->ReleaseByteArrayElements(bytes, data, JNI_ABORT);
    if (core == nullptr) return 0;

    auto* d = new Document();
    d->core = core;
    return reinterpret_cast<jlong>(d);
}

// Opens a document from a descriptor, read on demand for its whole life (#147, #148): a
// content URI has a descriptor but no path. The core owns `fd` from here, and closes it
// whether or not the open succeeds.
JNIEXPORT jlong JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeOpenFd(JNIEnv* env, jobject, jint fd, jbyteArray passwordUtf8) {
    jbyte* pw = passwordUtf8 != nullptr ? env->GetByteArrayElements(passwordUtf8, nullptr) : nullptr;
    megapdf_document* core = megapdf_open_fd(static_cast<int>(fd), reinterpret_cast<const char*>(pw));
    if (pw != nullptr) env->ReleaseByteArrayElements(passwordUtf8, pw, JNI_ABORT);
    if (core == nullptr) return 0;

    auto* d = new Document();
    d->core = core;
    return reinterpret_cast<jlong>(d);
}

// Opens a document from a file path, read on demand (#147, #148). The path arrives as
// NUL-terminated UTF-8 bytes for the same reason the password does.
JNIEXPORT jlong JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeOpenFile(JNIEnv* env, jobject, jbyteArray pathUtf8, jbyteArray passwordUtf8) {
    jbyte* path = env->GetByteArrayElements(pathUtf8, nullptr);
    jbyte* pw = passwordUtf8 != nullptr ? env->GetByteArrayElements(passwordUtf8, nullptr) : nullptr;
    megapdf_document* core = megapdf_open_file(reinterpret_cast<const char*>(path), reinterpret_cast<const char*>(pw));
    if (pw != nullptr) env->ReleaseByteArrayElements(passwordUtf8, pw, JNI_ABORT);
    env->ReleaseByteArrayElements(pathUtf8, path, JNI_ABORT);
    if (core == nullptr) return 0;

    auto* d = new Document();
    d->core = core;
    return reinterpret_cast<jlong>(d);
}

// nativeOpenFile with the credentials `like` was opened with (#132, #148).
JNIEXPORT jlong JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeOpenFileLike(JNIEnv* env, jobject, jlong like, jbyteArray pathUtf8) {
    jbyte* path = env->GetByteArrayElements(pathUtf8, nullptr);
    megapdf_document* core =
        megapdf_open_file_like(reinterpret_cast<Document*>(like)->core, reinterpret_cast<const char*>(path));
    env->ReleaseByteArrayElements(pathUtf8, path, JNI_ABORT);
    if (core == nullptr) return 0;

    auto* d = new Document();
    d->core = core;
    return reinterpret_cast<jlong>(d);
}

// Whether the document reads the file `fd` is open on (#147); `fd` stays the caller's.
JNIEXPORT jboolean JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeReadsFd(JNIEnv*, jobject, jlong handle, jint fd) {
    return megapdf_reads_fd(reinterpret_cast<Document*>(handle)->core, static_cast<int>(fd)) == 1 ? JNI_TRUE : JNI_FALSE;
}

// Moves the document onto a private copy of its file before that file is written in place
// (#147). The core's status: 0, or -9 when the copy could not be made.
JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeReadFromCopy(JNIEnv* env, jobject, jlong handle, jbyteArray pathUtf8) {
    jbyte* path = env->GetByteArrayElements(pathUtf8, nullptr);
    const int status = megapdf_read_from_copy(reinterpret_cast<Document*>(handle)->core, reinterpret_cast<const char*>(path));
    env->ReleaseByteArrayElements(pathUtf8, path, JNI_ABORT);
    return static_cast<jint>(status);
}

JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeLastError(JNIEnv*, jobject) {
    return static_cast<jint>(megapdf_last_error());
}

JNIEXPORT void JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeCloseDocument(JNIEnv*, jobject, jlong handle) {
    auto* d = reinterpret_cast<Document*>(handle);
    megapdf_close(d->core);   // form environment, any page still open, then the document
    delete d;
}

JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativePageCount(JNIEnv*, jobject, jlong handle) {
    return megapdf_page_count(reinterpret_cast<Document*>(handle)->core);
}

// megapdf_document_flags() (#457): MEGAPDF_DOC_* bits, read once at open alongside the page
// count and security info. Cheap (a form-type check, and only for XFA_FULL a substring search
// already this cheap in megapdf_search_page), so no caching is needed on this side either.
JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeDocumentFlags(JNIEnv*, jobject, jlong handle) {
    return static_cast<jint>(megapdf_document_flags(reinterpret_cast<Document*>(handle)->core));
}

// megapdf_signatures_remove() (#576): takes every signature field out of the AcroForm field
// tree, value and widget both (PDFium patch 0028, FPDFDoc_RemoveFormField) — the same call
// Windows and the Avalonia desktops make, through the same shared core. Returns the number
// removed, 0 on an unsigned document, -1 on a null document. The caller re-reads
// nativeDocumentFlags() afterwards rather than trusting this count alone, the same way the
// .NET callers re-read IsSigned from the document rather than the removal's own return value.
JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeRemoveDigitalSignatures(JNIEnv*, jobject, jlong handle) {
    return static_cast<jint>(megapdf_signatures_remove(reinterpret_cast<Document*>(handle)->core));
}

JNIEXPORT jlong JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeOpenPage(JNIEnv*, jobject, jlong handle, jint index) {
    auto* d = reinterpret_cast<Document*>(handle);
    megapdf_page* core = megapdf_load_page(d->core, index);   // FORM_OnAfterLoadPage inside
    if (core == nullptr) return 0;
    auto* p = new Page();
    p->core = core;
    p->owner = d;
    return reinterpret_cast<jlong>(p);
}

JNIEXPORT void JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeClosePage(JNIEnv*, jobject, jlong handle) {
    auto* p = reinterpret_cast<Page*>(handle);
    megapdf_close_page(p->core);   // FORM_OnBeforeClosePage + FPDF_ClosePage inside
    delete p;
}

JNIEXPORT jdouble JNICALL
Java_com_megapdf_engine_PdfiumNative_nativePageWidth(JNIEnv*, jobject, jlong handle) {
    return megapdf_page_width(reinterpret_cast<Page*>(handle)->core);
}

JNIEXPORT jdouble JNICALL
Java_com_megapdf_engine_PdfiumNative_nativePageHeight(JNIEnv*, jobject, jlong handle) {
    return megapdf_page_height(reinterpret_cast<Page*>(handle)->core);
}

// The aspect-preserving render clamp (#93/#111): [width, height] for an ideal size.
JNIEXPORT jintArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeRenderSize(JNIEnv* env, jobject, jdouble idealWidth,
                                                      jdouble idealHeight) {
    int w = 0, h = 0;
    megapdf_render_size(idealWidth, idealHeight, &w, &h);
    const jint pair[2] = {w, h};
    jintArray out = env->NewIntArray(2);
    if (out != nullptr) env->SetIntArrayRegion(out, 0, 2, pair);
    return out;
}

// Renders into the ARGB_8888 bitmap: the core draws the white ground, the page
// content and the live form-field values in RGBA byte order to match the
// buffer, and refuses (false, never a crash) anything past the render clamp.
//
// [tintFlags] is MEGAPDF_RENDER_SEPIA or MEGAPDF_RENDER_NIGHT, or 0 for the page as
// drawn (#513). Contract 7 grew by flag values rather than by parameters, so the tint
// is ORed onto the byte order this binding already passes; the core refuses both bits
// at once, and PageTint on the Kotlin side can only ever produce one of them.
JNIEXPORT jboolean JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeRenderPage(JNIEnv* env, jobject, jlong handle,
                                                      jobject bitmap, jint tintFlags) {
    auto* p = reinterpret_cast<Page*>(handle);

    AndroidBitmapInfo info;
    if (AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS ||
        info.format != ANDROID_BITMAP_FORMAT_RGBA_8888) {
        return JNI_FALSE;
    }
    void* pixels = nullptr;
    if (AndroidBitmap_lockPixels(env, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS) {
        return JNI_FALSE;
    }
    const int status = megapdf_render(p->core, pixels, static_cast<int>(info.width), static_cast<int>(info.height),
                                      static_cast<int>(info.stride),
                                      MEGAPDF_RENDER_RGBA | static_cast<unsigned>(tintFlags));
    AndroidBitmap_unlockPixels(env, bitmap);
    return status == MEGAPDF_OK ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeSave(JNIEnv* env, jobject, jlong handle,
                                                jobject outputStream) {
    auto* d = reinterpret_cast<Document*>(handle);
    jclass streamClass = env->GetObjectClass(outputStream);
    jmethodID write = env->GetMethodID(streamClass, "write", "([BII)V");
    if (write == nullptr) return JNI_FALSE;

    // The core commits any in-progress form edit and does the full rewrite (#97, #110).
    StreamWriter writer{env, outputStream, write, false};
    const int status = megapdf_save(d->core, WriteToStream, &writer);
    return (status == MEGAPDF_OK && !writer.failed) ? JNI_TRUE : JNI_FALSE;
}

// --- Document security (#131). [encrypted, revision, permissions, full access].
JNIEXPORT jintArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeSecurityInfo(JNIEnv* env, jobject, jlong handle) {
    megapdf_security s{};
    megapdf_security_info(reinterpret_cast<Document*>(handle)->core, &s);
    const jint values[4] = {s.encrypted, s.revision, static_cast<jint>(s.permissions), s.full_access};
    jintArray out = env->NewIntArray(4);
    if (out != nullptr) env->SetIntArrayRegion(out, 0, 4, values);
    return out;
}

// #558: the person was told what the document's author asked and chose to continue anyway.
// For this open only, in memory; megapdf_security_info() above goes on reporting the
// permissions the file carries, so the request is still there to be shown.
JNIEXPORT void JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeSecurityOverride(JNIEnv*, jobject, jlong handle, jboolean allow) {
    megapdf_security_override(reinterpret_cast<Document*>(handle)->core, allow ? 1 : 0);
}

// Passwords arrive as NUL-terminated UTF-8 bytes rather than jstrings: JNI's "modified
// UTF-8" writes characters outside the BMP differently from the UTF-8 a PDF's security
// handler hashes. Returns the core's status; MEGAPDF_ERR_RESTRICTED without full access.
JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeSaveWithSecurity(JNIEnv* env, jobject, jlong handle, jobject outputStream,
                                                           jbyteArray userUtf8, jbyteArray ownerUtf8,
                                                           jint permissions) {
    auto* d = reinterpret_cast<Document*>(handle);
    jclass streamClass = env->GetObjectClass(outputStream);
    jmethodID write = env->GetMethodID(streamClass, "write", "([BII)V");
    if (write == nullptr) return MEGAPDF_ERR_ARGUMENT;

    jbyte* user = env->GetByteArrayElements(userUtf8, nullptr);
    jbyte* owner = ownerUtf8 != nullptr ? env->GetByteArrayElements(ownerUtf8, nullptr) : nullptr;
    StreamWriter writer{env, outputStream, write, false};
    int status = megapdf_save_with_security(d->core, reinterpret_cast<const char*>(user),
                                            reinterpret_cast<const char*>(owner),
                                            static_cast<unsigned int>(permissions), WriteToStream, &writer);
    if (owner != nullptr) env->ReleaseByteArrayElements(ownerUtf8, owner, JNI_ABORT);
    env->ReleaseByteArrayElements(userUtf8, user, JNI_ABORT);
    if (status == MEGAPDF_OK && writer.failed) status = MEGAPDF_ERR_PDFIUM;
    return status;
}

JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeSaveWithoutSecurity(JNIEnv* env, jobject, jlong handle,
                                                              jobject outputStream) {
    auto* d = reinterpret_cast<Document*>(handle);
    jclass streamClass = env->GetObjectClass(outputStream);
    jmethodID write = env->GetMethodID(streamClass, "write", "([BII)V");
    if (write == nullptr) return MEGAPDF_ERR_ARGUMENT;

    StreamWriter writer{env, outputStream, write, false};
    int status = megapdf_save_without_security(d->core, WriteToStream, &writer);
    if (status == MEGAPDF_OK && writer.failed) status = MEGAPDF_ERR_PDFIUM;
    return status;
}

// Bakes what would print into page content (#682), on a copy the caller opened from saved
// bytes: megapdf_flatten_all_for_print() changes the document it is given. Returns the core's
// status.
JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeFlattenForPrint(JNIEnv*, jobject, jlong handle) {
    auto* d = reinterpret_cast<Document*>(handle);
    return megapdf_flatten_all_for_print(d->core);
}

}  // extern "C"

// --- Checkbox surface (#15). Behavioral reference: PdfiumEngine.cs; the
// --- heuristic constants and MegaPDF_Id tagging are SDD §6.2 contracts.

namespace {


// Reads MegaPDF_Id from an annot; empty string when absent.
// ---- Added text (#34): the MegaPDFTextBox representation is written and read by
// the core (#109); this shim only marshals.

std::vector<jchar> JavaChars(JNIEnv* env, jstring s) {
    const jchar* chars = env->GetStringChars(s, nullptr);
    const jsize len = env->GetStringLength(s);
    std::vector<jchar> out(chars, chars + len);
    env->ReleaseStringChars(s, chars);
    return out;
}

}  // namespace

extern "C" {

// Widget checkbox, radio and text fields, packed [type, checked, l, b, r, t, flags, maxLength] per
// field - read through the core's form environment (#107); the kind filter is this
// platform's choice of what to surface. Type 1 is a text field (#701), whose current
// value comes from nativeFormTextValues, in the same order.
JNIEXPORT jdoubleArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeFormFieldsPacked(JNIEnv* env, jobject,
                                                            jlong handle) {
    auto* p = reinterpret_cast<Page*>(handle);
    std::vector<double> packed;
    if (megapdf_form_fields* fields = megapdf_form_fields_load(p->core)) {
        const size_t count = megapdf_form_field_count(fields);
        for (size_t i = 0; i < count; i++) {
            megapdf_form_field f{};
            if (megapdf_form_field_get(fields, i, &f) != MEGAPDF_OK) continue;
            if (f.kind != MEGAPDF_FIELD_CHECKBOX && f.kind != MEGAPDF_FIELD_RADIO &&
                f.kind != MEGAPDF_FIELD_TEXT) continue;
            // PDFium's FPDF_FORMFIELD_RADIOBUTTON (3), _CHECKBOX (2) and _TEXTFIELD (1), which Kotlin decodes.
            packed.push_back(f.kind == MEGAPDF_FIELD_RADIO ? 3.0 : f.kind == MEGAPDF_FIELD_TEXT ? 1.0 : 2.0);
            packed.push_back(f.is_checked ? 1 : 0);
            packed.push_back(f.bounds.left);
            packed.push_back(f.bounds.bottom);
            packed.push_back(f.bounds.right);
            packed.push_back(f.bounds.top);
            // #712: the core's own flags and /MaxLen, in place of a height guess on this side.
            packed.push_back(static_cast<double>(megapdf_form_field_flags(fields, i)));
            packed.push_back(static_cast<double>(megapdf_form_field_max_length(fields, i)));
        }
        megapdf_form_fields_free(fields);
    }
    jdoubleArray out = env->NewDoubleArray(static_cast<jsize>(packed.size()));
    if (out && !packed.empty()) {
        env->SetDoubleArrayRegion(out, 0, static_cast<jsize>(packed.size()), packed.data());
    }
    return out;
}

// The current value of each text field nativeFormFieldsPacked reported (type 1), in
// the same order (#701). Read from the same snapshot of the form, in the core.
JNIEXPORT jobjectArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeFormTextValues(JNIEnv* jni, jobject, jlong handle) {
    auto* p = reinterpret_cast<Page*>(handle);
    std::vector<std::vector<jchar>> values;
    if (megapdf_form_fields* fields = megapdf_form_fields_load(p->core)) {
        const size_t count = megapdf_form_field_count(fields);
        for (size_t i = 0; i < count; i++) {
            megapdf_form_field f{};
            if (megapdf_form_field_get(fields, i, &f) != MEGAPDF_OK) continue;
            if (f.kind != MEGAPDF_FIELD_TEXT) continue;
            const size_t n = megapdf_form_field_string(fields, i, MEGAPDF_FIELD_VALUE, nullptr, 0);
            std::vector<jchar> value(n);
            if (n > 0) {
                megapdf_form_field_string(fields, i, MEGAPDF_FIELD_VALUE,
                                          reinterpret_cast<unsigned short*>(value.data()), n);
            }
            values.push_back(std::move(value));
        }
        megapdf_form_fields_free(fields);
    }
    jclass stringClass = jni->FindClass("java/lang/String");
    jobjectArray out = jni->NewObjectArray(static_cast<jsize>(values.size()), stringClass, nullptr);
    for (size_t i = 0; i < values.size(); i++) {
        jstring s = jni->NewString(values[i].data(), static_cast<jsize>(values[i].size()));
        jni->SetObjectArrayElement(out, static_cast<jsize>(i), s);
        jni->DeleteLocalRef(s);
    }
    return out;
}

// Sets the text of the field under (x, y), page coordinates (#701): click to focus,
// select all, replace, release focus - one implementation, in the core. True when the
// core accepted the call (it reports no more than that; the caller reads the value back).
JNIEXPORT jboolean JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeFormSetText(JNIEnv* jni, jobject, jlong handle,
                                                       jdouble x, jdouble y, jstring value) {
    auto* p = reinterpret_cast<Page*>(handle);
    std::vector<jchar> wide = JavaChars(jni, value);
    wide.push_back(0);
    return megapdf_form_set_text(p->core, x, y,
                                 reinterpret_cast<const unsigned short*>(wide.data())) == MEGAPDF_OK;
}

// ---- Text selection (#710): contract 11's snapshot, handed to Kotlin as an opaque handle.
// Every call after the load reads only the snapshot (no lock, any thread); free must not race.

// Reads the page's text into a snapshot; 0 when the document has closed.
JNIEXPORT jlong JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeSelectableLoad(JNIEnv*, jobject, jlong handle) {
    auto* p = reinterpret_cast<Page*>(handle);
    return reinterpret_cast<jlong>(megapdf_selectable_load(p->core));
}

JNIEXPORT void JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeSelectableFree(JNIEnv*, jobject, jlong selectable) {
    megapdf_selectable_free(reinterpret_cast<megapdf_selectable*>(selectable));
}

JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeSelectableLength(JNIEnv*, jobject, jlong selectable) {
    return megapdf_selectable_length(reinterpret_cast<megapdf_selectable*>(selectable));
}

JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeSelectableCaretAt(JNIEnv*, jobject, jlong selectable,
                                                             jdouble x, jdouble y, jdouble tolerance) {
    return megapdf_selectable_caret_at(reinterpret_cast<megapdf_selectable*>(selectable), x, y, tolerance);
}

// [start, end] carets of the word (kind 0) or line (kind 1) at the point; empty when none.
JNIEXPORT jintArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeSelectableRangeAt(JNIEnv* env, jobject, jlong selectable,
                                                             jdouble x, jdouble y, jdouble tolerance,
                                                             jint kind) {
    auto* s = reinterpret_cast<megapdf_selectable*>(selectable);
    int start = 0, end = 0;
    const int n = kind == 1 ? megapdf_selectable_line_at(s, x, y, tolerance, &start, &end)
                            : megapdf_selectable_word_at(s, x, y, tolerance, &start, &end);
    jintArray out = env->NewIntArray(n > 0 ? 2 : 0);
    if (out && n > 0) {
        const jint both[2] = {start, end};
        env->SetIntArrayRegion(out, 0, 2, both);
    }
    return out;
}

JNIEXPORT jstring JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeSelectableText(JNIEnv* env, jobject, jlong selectable,
                                                          jint start, jint end) {
    auto* s = reinterpret_cast<megapdf_selectable*>(selectable);
    const size_t n = megapdf_selectable_text(s, start, end, nullptr, 0);
    std::vector<jchar> text(n);
    if (n > 0) {
        megapdf_selectable_text(s, start, end, reinterpret_cast<unsigned short*>(text.data()), n);
    }
    return env->NewString(text.data(), static_cast<jsize>(n));
}

// One [l, b, r, t] per line the range touches, crop space, bottom-left origin.
JNIEXPORT jdoubleArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeSelectableRects(JNIEnv* env, jobject, jlong selectable,
                                                           jint start, jint end) {
    auto* s = reinterpret_cast<megapdf_selectable*>(selectable);
    const size_t n = megapdf_selectable_rects(s, start, end, nullptr, 0);
    std::vector<megapdf_rect> rects(n);
    if (n > 0) megapdf_selectable_rects(s, start, end, rects.data(), n);
    std::vector<double> packed;
    for (const auto& r : rects) {
        packed.push_back(r.left);
        packed.push_back(r.bottom);
        packed.push_back(r.right);
        packed.push_back(r.top);
    }
    jdoubleArray out = env->NewDoubleArray(static_cast<jsize>(packed.size()));
    if (out && !packed.empty()) {
        env->SetDoubleArrayRegion(out, 0, static_cast<jsize>(packed.size()), packed.data());
    }
    return out;
}

// Simulated click in page coordinates (PDF bottom-left origin, crop space) —
// toggles the field under the point through PDFium's form machinery, keeping
// /V, /AS and radio-group siblings consistent. One implementation, in the core.
JNIEXPORT void JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeClickAt(JNIEnv*, jobject, jlong handle,
                                                   jdouble x, jdouble y) {
    auto* p = reinterpret_cast<Page*>(handle);
    megapdf_form_click(p->core, x, y);
}

// Drawn-checkbox candidates, packed [l, b, r, t] per square. Contract constants:
// stroked-not-filled paths, 6-24pt on both axes, squareness within 25%.
JNIEXPORT jdoubleArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeDetectSquaresPacked(JNIEnv* env, jobject,
                                                                jlong handle) {
    // The heuristic itself lives in the shared core (#33) — this is marshalling
    // only, which is what this shim was always supposed to be.
    auto* p = reinterpret_cast<Page*>(handle);
    const size_t count = megapdf_detect_checkbox_squares(p->core, nullptr, 0);
    std::vector<megapdf_rect> rects(count);
    if (count > 0) megapdf_detect_checkbox_squares(p->core, rects.data(), count);

    std::vector<double> packed;
    packed.reserve(count * 4);
    for (const megapdf_rect& r : rects) {
        packed.push_back(r.left);
        packed.push_back(r.bottom);
        packed.push_back(r.right);
        packed.push_back(r.top);
    }
    jdoubleArray out = env->NewDoubleArray(static_cast<jsize>(packed.size()));
    if (out && !packed.empty()) {
        env->SetDoubleArrayRegion(out, 0, static_cast<jsize>(packed.size()), packed.data());
    }
    return out;
}

// Adds the ✗ check-mark stamp over a drawn square, tagged MegaPDF_Id = id
// ("mark:..."): geometry and ink are the core's (#108).
JNIEXPORT jboolean JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeAddCheckMark(JNIEnv* env, jobject, jlong handle,
                                                        jdouble l, jdouble b, jdouble r,
                                                        jdouble t, jstring id) {
    auto* p = reinterpret_cast<Page*>(handle);
    const megapdf_rect square{l, b, r, t};
    std::vector<jchar> wide = JavaChars(env, id);
    wide.push_back(0);   // the core wants a NUL-terminated id
    return megapdf_add_check_mark(p->core, &square, MEGAPDF_MARK_CROSS, wide.data()) == MEGAPDF_OK ? JNI_TRUE : JNI_FALSE;
}

// ---- Added text (#34) -------------------------------------------------------

// Places `text` with its baseline starting at crop-space (x, y) in the named
// base-14 face, tagged with the MegaPDFTextBox mark and the given id — all in
// the core (#109), which also rejects any face outside the three (#43).
JNIEXPORT jboolean JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeAddTextBox(JNIEnv* env, jobject, jlong handle,
                                                      jstring text, jstring fontName,
                                                      jdouble fontSize,
                                                      jdouble x, jdouble y, jstring id) {
    auto* p = reinterpret_cast<Page*>(handle);
    std::vector<jchar> wideText = JavaChars(env, text);
    wideText.push_back(0);
    std::vector<jchar> wideId = JavaChars(env, id);
    wideId.push_back(0);
    const char* faceUtf8 = env->GetStringUTFChars(fontName, nullptr);
    int index = -1;
    const int status = megapdf_add_text_box(p->core, -1, wideText.data(), faceUtf8, fontSize, x, y, wideId.data(), &index);
    env->ReleaseStringUTFChars(fontName, faceUtf8);
    return status == MEGAPDF_OK ? JNI_TRUE : JNI_FALSE;
}

// ---- Whiteouts (#3) ----------------------------------------------------------
//
// A whiteout is a white-filled path object marked MegaPDFWhiteout (contract 5, same as
// added text): it covers what was already drawn rather than deleting it, so detaching one
// (nativeDetachObject/nativeRestoreObject, already bound above for the body-text editor)
// uncovers the content again. There is no native move; the app synthesizes one the same
// way it already synthesizes moving a signature — detach the one that is there, add a
// fresh one at the new bounds.

// Appends a whiteout over crop-space (l, b, r, t); its object index, or -1 on failure.
JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeAddWhiteout(JNIEnv*, jobject, jlong handle,
                                                       jdouble l, jdouble b, jdouble r, jdouble t) {
    auto* p = reinterpret_cast<Page*>(handle);
    const megapdf_rect bounds{l, b, r, t};
    int index = -1;
    return megapdf_add_whiteout(p->core, &bounds, &index) == MEGAPDF_OK
               ? static_cast<jint>(index) : -1;
}

// [objectIndex, l, b, r, t] per whiteout on the page, in object order.
JNIEXPORT jdoubleArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeWhiteoutsPacked(JNIEnv* env, jobject, jlong handle) {
    auto* p = reinterpret_cast<Page*>(handle);
    std::vector<megapdf_object_rect> rects(megapdf_whiteouts(p->core, nullptr, 0));
    if (!rects.empty()) megapdf_whiteouts(p->core, rects.data(), rects.size());
    std::vector<double> packed;
    packed.reserve(rects.size() * 5);
    for (const auto& rect : rects) {
        packed.push_back(static_cast<double>(rect.object_index));
        packed.push_back(rect.bounds.left);
        packed.push_back(rect.bounds.bottom);
        packed.push_back(rect.bounds.right);
        packed.push_back(rect.bounds.top);
    }
    jdoubleArray out = env->NewDoubleArray(static_cast<jsize>(packed.size()));
    if (out && !packed.empty()) {
        env->SetDoubleArrayRegion(out, 0, static_cast<jsize>(packed.size()), packed.data());
    }
    return out;
}

}  // extern "C"

namespace {

// The core's text-box listing, decoded once for the four aligned arrays below.
struct BoxRow {
    int objectIndex;
    std::vector<jchar> id;
    std::vector<jchar> font;
    std::vector<jchar> text;
    megapdf_rect bounds;
    double fontSize;
};

std::vector<jchar> CoreString(const megapdf_text* t, size_t i, megapdf_text_field field) {
    const size_t n = megapdf_text_run_string(t, i, field, nullptr, 0);
    std::vector<jchar> out(n);
    if (n > 0) megapdf_text_run_string(t, i, field, out.data(), n);
    return out;
}

std::vector<BoxRow> LoadBoxes(const Page* p) {
    std::vector<BoxRow> rows;
    megapdf_text* t = megapdf_text_load(p->core, MEGAPDF_TEXT_BOXES_ONLY);
    if (t == nullptr) return rows;
    for (size_t i = 0; i < megapdf_text_run_count(t); i++) {
        megapdf_text_run r{};
        if (megapdf_text_run_get(t, i, &r) != MEGAPDF_OK) continue;
        BoxRow row;
        row.objectIndex = r.object_index;
        row.id = CoreString(t, i, MEGAPDF_TEXT_RUN_BOX_ID);
        if (row.id.empty()) {
            // A box written before the id param existed (shipping Windows 1.6.x): its
            // handle is its position, which the core's find understands too.
            const std::string fallback = "text:untagged#" + std::to_string(r.object_index);
            row.id.assign(fallback.begin(), fallback.end());
        }
        row.font = CoreString(t, i, MEGAPDF_TEXT_RUN_BOX_FONT);
        if (row.font.empty()) {
            const std::string fallback = "Helvetica";   // every box written before #43
            row.font.assign(fallback.begin(), fallback.end());
        }
        row.text = CoreString(t, i, MEGAPDF_TEXT_RUN_TEXT);
        row.bounds = r.bounds;
        row.fontSize = r.font_size;
        rows.push_back(std::move(row));
    }
    megapdf_text_free(t);
    return rows;
}

jobjectArray StringArray(JNIEnv* env, const std::vector<std::vector<jchar>>& items) {
    jclass stringClass = env->FindClass("java/lang/String");
    jobjectArray out = env->NewObjectArray(static_cast<jsize>(items.size()), stringClass, nullptr);
    for (size_t i = 0; i < items.size(); i++) {
        jstring s = env->NewString(items[i].data(), static_cast<jsize>(items[i].size()));
        env->SetObjectArrayElement(out, static_cast<jsize>(i), s);
        env->DeleteLocalRef(s);
    }
    return out;
}

}  // namespace

extern "C" {

// The face of each box, aligned with nativeTextBoxIds.
JNIEXPORT jobjectArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeTextBoxFonts(JNIEnv* env, jobject, jlong handle) {
    std::vector<std::vector<jchar>> items;
    for (auto& row : LoadBoxes(reinterpret_cast<Page*>(handle))) items.push_back(std::move(row.font));
    return StringArray(env, items);
}

// Ids of the MegaPDF text boxes on the page, in page-object order.
JNIEXPORT jobjectArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeTextBoxIds(JNIEnv* env, jobject, jlong handle) {
    std::vector<std::vector<jchar>> items;
    for (auto& row : LoadBoxes(reinterpret_cast<Page*>(handle))) items.push_back(std::move(row.id));
    return StringArray(env, items);
}

// The text of each box, aligned with nativeTextBoxIds.
JNIEXPORT jobjectArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeTextBoxTexts(JNIEnv* env, jobject, jlong handle) {
    std::vector<std::vector<jchar>> items;
    for (auto& row : LoadBoxes(reinterpret_cast<Page*>(handle))) items.push_back(std::move(row.text));
    return StringArray(env, items);
}

// [l, b, r, t, fontSize] per text box, aligned with nativeTextBoxIds.
JNIEXPORT jdoubleArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeTextBoxRectsPacked(JNIEnv* env, jobject,
                                                              jlong handle) {
    std::vector<double> packed;
    for (const auto& row : LoadBoxes(reinterpret_cast<Page*>(handle))) {
        packed.push_back(row.bounds.left);
        packed.push_back(row.bounds.bottom);
        packed.push_back(row.bounds.right);
        packed.push_back(row.bounds.top);
        packed.push_back(row.fontSize);
    }
    jdoubleArray out = env->NewDoubleArray(static_cast<jsize>(packed.size()));
    if (out && !packed.empty()) {
        env->SetDoubleArrayRegion(out, 0, static_cast<jsize>(packed.size()), packed.data());
    }
    return out;
}

// Translates the box so its lower-left corner lands on crop-space (x, y).
JNIEXPORT jboolean JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeMoveTextBox(JNIEnv* env, jobject, jlong handle,
                                                       jstring id, jdouble x, jdouble y) {
    auto* p = reinterpret_cast<Page*>(handle);
    std::vector<jchar> wide = JavaChars(env, id);
    wide.push_back(0);
    const int index = megapdf_find_text_box(p->core, wide.data());
    if (index < 0) return JNI_FALSE;
    return megapdf_move_text_box(p->core, index, x, y) == MEGAPDF_OK ? JNI_TRUE : JNI_FALSE;
}

// Removes the box with the given id. Already gone counts as success, so an undo
// that races a re-render cannot fail.
JNIEXPORT jboolean JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeRemoveTextBox(JNIEnv* env, jobject, jlong handle,
                                                         jstring id) {
    auto* p = reinterpret_cast<Page*>(handle);
    std::vector<jchar> wide = JavaChars(env, id);
    wide.push_back(0);
    return megapdf_remove_text_box(p->core, wide.data()) == MEGAPDF_OK ? JNI_TRUE : JNI_FALSE;
}

// MegaPDF_Id per annot index ("" for annots that aren't ours), from the core's
// stamp list; the array is indexed by annotation so Kotlin's Stamp.annotIndex holds.
JNIEXPORT jobjectArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeAnnotIds(JNIEnv* env, jobject, jlong handle) {
    auto* p = reinterpret_cast<Page*>(handle);
    // Indexed by annotation, up to the last MegaPDF stamp: Kotlin's Stamp.annotIndex
    // is a position in this array, and annotations after the last stamp are not ours.
    std::vector<std::vector<jchar>> ids;
    if (megapdf_stamps* stamps = megapdf_stamps_load(p->core)) {
        for (size_t i = 0; i < megapdf_stamp_count(stamps); i++) {
            megapdf_stamp st{};
            if (megapdf_stamp_get(stamps, i, &st) != MEGAPDF_OK || st.annot_index < 0) continue;
            if (static_cast<size_t>(st.annot_index) >= ids.size()) ids.resize(static_cast<size_t>(st.annot_index) + 1);
            const size_t n = megapdf_stamp_id(stamps, i, nullptr, 0);
            std::vector<jchar> id(n);
            if (n > 0) megapdf_stamp_id(stamps, i, id.data(), n);
            ids[static_cast<size_t>(st.annot_index)] = std::move(id);
        }
        megapdf_stamps_free(stamps);
    }
    const int count = static_cast<int>(ids.size());
    jclass stringClass = env->FindClass("java/lang/String");
    jobjectArray out = env->NewObjectArray(count, stringClass, nullptr);
    for (int i = 0; i < count; i++) {
        jstring s = env->NewString(ids[i].data(), static_cast<jsize>(ids[i].size()));
        env->SetObjectArrayElement(out, i, s);
        env->DeleteLocalRef(s);
    }
    return out;
}

// Annot rects packed [l, b, r, t] per annot index, aligned with nativeAnnotIds
// (zeros for annots that aren't ours), crop space.
JNIEXPORT jdoubleArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeAnnotRectsPacked(JNIEnv* env, jobject,
                                                            jlong handle) {
    auto* p = reinterpret_cast<Page*>(handle);
    std::vector<double> packed;
    if (megapdf_stamps* stamps = megapdf_stamps_load(p->core)) {
        for (size_t i = 0; i < megapdf_stamp_count(stamps); i++) {
            megapdf_stamp st{};
            if (megapdf_stamp_get(stamps, i, &st) != MEGAPDF_OK || st.annot_index < 0) continue;
            if (packed.size() < (static_cast<size_t>(st.annot_index) + 1) * 4) packed.resize((static_cast<size_t>(st.annot_index) + 1) * 4, 0.0);
            packed[st.annot_index * 4 + 0] = st.bounds.left;
            packed[st.annot_index * 4 + 1] = st.bounds.bottom;
            packed[st.annot_index * 4 + 2] = st.bounds.right;
            packed[st.annot_index * 4 + 3] = st.bounds.top;
        }
        megapdf_stamps_free(stamps);
    }
    jdoubleArray out = env->NewDoubleArray(static_cast<jsize>(packed.size()));
    if (out && !packed.empty()) {
        env->SetDoubleArrayRegion(out, 0, static_cast<jsize>(packed.size()), packed.data());
    }
    return out;
}

JNIEXPORT jboolean JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeRemoveAnnot(JNIEnv*, jobject, jlong handle,
                                                       jint index) {
    auto* p = reinterpret_cast<Page*>(handle);
    return megapdf_remove_annotation(p->core, index) == MEGAPDF_OK ? JNI_TRUE : JNI_FALSE;
}

// --- Signature stamps (#17), placed by the core (#108).

// Places an image stamp over [l, b, r, t] (crop space), tagged MegaPDF_Id = id
// ("sig:..."). Pixels are ARGB ints (Android Bitmap layout); the core takes BGRA bytes.
JNIEXPORT jboolean JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeAddImageStamp(JNIEnv* env, jobject, jlong handle,
                                                         jintArray pixels, jint pw, jint ph,
                                                         jdouble l, jdouble b, jdouble r,
                                                         jdouble t, jstring id) {
    auto* p = reinterpret_cast<Page*>(handle);
    if (pw <= 0 || ph <= 0) return JNI_FALSE;
    std::vector<uint8_t> bgra(static_cast<size_t>(pw) * ph * 4);
    {
        jint* src = env->GetIntArrayElements(pixels, nullptr);
        for (int y = 0; y < ph; y++) {
            for (int x = 0; x < pw; x++) {
                const uint32_t argb = static_cast<uint32_t>(src[y * pw + x]);
                uint8_t* px = &bgra[(static_cast<size_t>(y) * pw + x) * 4];
                px[0] = argb & 0xFF;          // B
                px[1] = (argb >> 8) & 0xFF;   // G
                px[2] = (argb >> 16) & 0xFF;  // R
                px[3] = (argb >> 24) & 0xFF;  // A
            }
        }
        env->ReleaseIntArrayElements(pixels, src, JNI_ABORT);
    }
    const megapdf_rect bounds{l, b, r, t};
    std::vector<jchar> wide = JavaChars(env, id);
    wide.push_back(0);   // the core wants a NUL-terminated id
    return megapdf_add_image_stamp(p->core, bgra.data(), pw, ph, &bounds, wide.data()) == MEGAPDF_OK ? JNI_TRUE : JNI_FALSE;
}

// Reads the stamp's image back at native pixel resolution (the core's rule, so
// repeated moves never lose resolution). Returns [width, height, argb...] or
// null when the annot has no image object.
JNIEXPORT jintArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeGetStampImagePacked(JNIEnv* env, jobject,
                                                               jlong handle,
                                                               jint annotIndex) {
    auto* p = reinterpret_cast<Page*>(handle);
    megapdf_image* img = megapdf_stamp_image_load(p->core, annotIndex);
    if (img == nullptr) return nullptr;
    const int w = megapdf_image_width(img);
    const int h = megapdf_image_height(img);
    std::vector<uint8_t> bgra(megapdf_image_pixels(img, nullptr, 0));
    megapdf_image_pixels(img, bgra.data(), bgra.size());
    megapdf_image_free(img);

    std::vector<jint> packed(static_cast<size_t>(w) * h + 2);
    packed[0] = w;
    packed[1] = h;
    for (size_t i = 0; i < static_cast<size_t>(w) * h; i++) {
        const uint8_t* px = &bgra[i * 4];
        // BGRA bytes -> ARGB int.
        packed[2 + i] = static_cast<jint>((static_cast<uint32_t>(px[3]) << 24) | (static_cast<uint32_t>(px[2]) << 16) |
                                          (static_cast<uint32_t>(px[1]) << 8) | px[0]);
    }
    jintArray result = env->NewIntArray(static_cast<jsize>(packed.size()));
    if (result != nullptr) {
        env->SetIntArrayRegion(result, 0, static_cast<jsize>(packed.size()), packed.data());
    }
    return result;
}

}  // extern "C"

// --- Text search (#26). Case-insensitive literal substring search — flags 0,
// --- no whole-word, no regex; the contract is shared across all platforms and,
// --- since #105, implemented once in the core.

extern "C" {

// Matches on the page, packed [rectCount, l, b, r, t...] per match (a match
// wrapping across lines has several rects), PDF points, bottom-left origin,
// crop-relative — the core's stream, handed through unchanged.
JNIEXPORT jdoubleArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeSearchPagePacked(JNIEnv* env, jobject,
                                                            jlong handle, jstring query) {
    auto* p = reinterpret_cast<Page*>(handle);
    std::vector<double> packed;
    const jsize len = env->GetStringLength(query);
    if (len > 0) {
        // jchar is already UTF-16; the core wants a NUL terminator.
        const jchar* chars = env->GetStringChars(query, nullptr);
        std::vector<unsigned short> wide(chars, chars + len);
        wide.push_back(0);
        env->ReleaseStringChars(query, chars);

        const size_t total = megapdf_search_page(p->core, wide.data(), nullptr, 0);
        packed.resize(total);
        if (total > 0) megapdf_search_page(p->core, wide.data(), packed.data(), total);
    }
    jdoubleArray out = env->NewDoubleArray(static_cast<jsize>(packed.size()));
    if (out && !packed.empty()) {
        env->SetDoubleArrayRegion(out, 0, static_cast<jsize>(packed.size()), packed.data());
    }
    return out;
}

}  // extern "C"

// --- The document's own text (#114): lines, the tiered edit and the byte-identical
// --- undo, all in the core (#106, #112, #116, #117). Marshalling only.

extern "C" {

// Per run: [objectIndex, l, b, r, t, fontSize, isTextBox, endsWithSeparator],
// preceded by the run count; then the line count and per line
// [l, b, r, t, runCount, runIndex...]. Crop space. Pairs with nativeTextRunStrings,
// which lists each run's text and font in the same order.
JNIEXPORT jdoubleArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeTextRunsPacked(JNIEnv* env, jobject, jlong handle) {
    auto* p = reinterpret_cast<Page*>(handle);
    std::vector<double> packed;
    if (megapdf_text* t = megapdf_text_load(p->core, MEGAPDF_TEXT_ALL)) {
        const size_t runs = megapdf_text_run_count(t);
        packed.push_back(static_cast<double>(runs));
        for (size_t i = 0; i < runs; i++) {
            megapdf_text_run r{};
            megapdf_text_run_get(t, i, &r);
            const std::vector<jchar> raw = CoreString(t, i, MEGAPDF_TEXT_RUN_TEXT);
            const bool separator = !raw.empty() && (raw.back() == ' ' || raw.back() == '\r' || raw.back() == '\n');
            packed.insert(packed.end(), {static_cast<double>(r.object_index), r.bounds.left, r.bounds.bottom,
                                         r.bounds.right, r.bounds.top, r.font_size, r.is_text_box ? 1.0 : 0.0,
                                         separator ? 1.0 : 0.0});
        }
        const size_t lines = megapdf_text_line_count(t);
        packed.push_back(static_cast<double>(lines));
        for (size_t j = 0; j < lines; j++) {
            megapdf_rect b{};
            megapdf_text_line_get(t, j, &b);
            const size_t n = megapdf_text_line_runs(t, j, nullptr, 0);
            std::vector<size_t> indices(n);
            if (n > 0) megapdf_text_line_runs(t, j, indices.data(), n);
            packed.insert(packed.end(), {b.left, b.bottom, b.right, b.top, static_cast<double>(n)});
            for (size_t k : indices) packed.push_back(static_cast<double>(k));
        }
        megapdf_text_free(t);
    }
    jdoubleArray out = env->NewDoubleArray(static_cast<jsize>(packed.size()));
    if (out && !packed.empty()) {
        env->SetDoubleArrayRegion(out, 0, static_cast<jsize>(packed.size()), packed.data());
    }
    return out;
}

// Each run's text then font, two entries per run, in nativeTextRunsPacked's order.
JNIEXPORT jobjectArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeTextRunStrings(JNIEnv* env, jobject, jlong handle) {
    auto* p = reinterpret_cast<Page*>(handle);
    std::vector<std::vector<jchar>> items;
    if (megapdf_text* t = megapdf_text_load(p->core, MEGAPDF_TEXT_ALL)) {
        for (size_t i = 0; i < megapdf_text_run_count(t); i++) {
            items.push_back(CoreString(t, i, MEGAPDF_TEXT_RUN_TEXT));
            items.push_back(CoreString(t, i, MEGAPDF_TEXT_RUN_FONT));
        }
        megapdf_text_free(t);
    }
    return StringArray(env, items);
}

// [status, outcome, originalHandle]: status 0 is success; outcome 0 means the run's own
// font drew the text, 1 a standard face; the handle is the untouched original (#117).
JNIEXPORT jlongArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeSetText(JNIEnv* env, jobject, jlong handle, jint objectIndex,
                                                  jstring text) {
    auto* p = reinterpret_cast<Page*>(handle);
    std::vector<jchar> wide = JavaChars(env, text);
    wide.push_back(0);
    int outcome = -1;
    megapdf_detached* original = nullptr;
    const int status = megapdf_set_text(p->core, objectIndex, wide.data(), 0, &outcome, &original);
    const jlong values[3] = {status, outcome, reinterpret_cast<jlong>(original)};
    jlongArray out = env->NewLongArray(3);
    if (out != nullptr) env->SetLongArrayRegion(out, 0, 3, values);
    return out;
}

JNIEXPORT jlong JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeDetachObject(JNIEnv*, jobject, jlong handle, jint objectIndex) {
    auto* p = reinterpret_cast<Page*>(handle);
    return reinterpret_cast<jlong>(megapdf_detach_object(p->core, objectIndex));
}

JNIEXPORT jboolean JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeRestoreObject(JNIEnv*, jobject, jlong handle, jlong detached,
                                                        jint objectIndex) {
    auto* p = reinterpret_cast<Page*>(handle);
    return megapdf_restore_object(p->core, reinterpret_cast<megapdf_detached*>(detached), objectIndex) == MEGAPDF_OK
               ? JNI_TRUE : JNI_FALSE;
}

// Undoes nativeSetText: the core takes the edited run off and puts the original back where it
// was, with any hidden copy of the run the edit took along (#136).
JNIEXPORT jboolean JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeRestoreOriginal(JNIEnv*, jobject, jlong handle, jlong original,
                                                          jint objectIndex) {
    auto* p = reinterpret_cast<Page*>(handle);
    if (megapdf_object_type(p->core, objectIndex) != 1) return JNI_FALSE;   // FPDF_PAGEOBJ_TEXT: the edited run
    return megapdf_restore_detached(p->core, reinterpret_cast<megapdf_detached*>(original)) == MEGAPDF_OK
               ? JNI_TRUE : JNI_FALSE;
}

static std::vector<int> JavaInts(JNIEnv* env, jintArray array) {
    std::vector<int> out;
    if (array == nullptr) return out;
    const jsize n = env->GetArrayLength(array);
    out.resize(static_cast<size_t>(n));
    if (n > 0) env->GetIntArrayRegion(array, 0, n, reinterpret_cast<jint*>(out.data()));
    return out;
}

// As nativeSetText for a whole line (#136): the text into the first index's run, the other runs
// and every run's hidden copies off the page, in one core call. [status, outcome, originalsHandle].
JNIEXPORT jlongArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeSetLineText(JNIEnv* env, jobject, jlong handle, jintArray objectIndices,
                                                      jstring text) {
    auto* p = reinterpret_cast<Page*>(handle);
    const std::vector<int> indices = JavaInts(env, objectIndices);
    std::vector<jchar> wide = JavaChars(env, text);
    wide.push_back(0);
    int outcome = -1;
    megapdf_detached* originals = nullptr;
    const int status = megapdf_set_line_text(p->core, indices.data(), indices.size(), wide.data(), 0, &outcome, &originals);
    const jlong values[3] = {status, outcome, reinterpret_cast<jlong>(originals)};
    jlongArray out = env->NewLongArray(3);
    if (out != nullptr) env->SetLongArrayRegion(out, 0, 3, values);
    return out;
}

// A line's runs and the hidden copies drawn under them (#136), off the page in one handle; 0 on refusal.
JNIEXPORT jlong JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeDetachTextRuns(JNIEnv* env, jobject, jlong handle, jintArray objectIndices) {
    auto* p = reinterpret_cast<Page*>(handle);
    const std::vector<int> indices = JavaInts(env, objectIndices);
    return reinterpret_cast<jlong>(megapdf_detach_text_runs(p->core, indices.data(), indices.size()));
}

// Undoes nativeSetLineText or nativeDetachTextRuns: every object back at its own index.
JNIEXPORT jboolean JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeRestoreDetached(JNIEnv*, jobject, jlong handle, jlong detached) {
    auto* p = reinterpret_cast<Page*>(handle);
    return megapdf_restore_detached(p->core, reinterpret_cast<megapdf_detached*>(detached)) == MEGAPDF_OK
               ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeDiscardDetached(JNIEnv*, jobject, jlong detached) {
    megapdf_discard_detached(reinterpret_cast<megapdf_detached*>(detached));
}

}  // extern "C"

extern "C" {

// 1 when the run at objectIndex can be changed without PDFium disturbing the rest of
// the page when it rewrites the content stream, 0 when not (#118).
JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeTextEditable(JNIEnv*, jobject, jlong handle, jint objectIndex) {
    auto* p = reinterpret_cast<Page*>(handle);
    return megapdf_text_editable(p->core, objectIndex);
}

// [status, editable, cause, where, changedPixels, totalPixels, maxShiftPt] (#128).
static jdoubleArray PackLayoutVerdict(JNIEnv* env, int status, const megapdf_layout_verdict& v) {
    const jdouble values[7] = {static_cast<jdouble>(status), static_cast<jdouble>(v.editable), static_cast<jdouble>(v.cause),
                               static_cast<jdouble>(v.where), static_cast<jdouble>(v.changed_pixels),
                               static_cast<jdouble>(v.total_pixels), v.max_shift_pt};
    jdoubleArray out = env->NewDoubleArray(7);
    if (out != nullptr) env->SetDoubleArrayRegion(out, 0, 7, values);
    return out;
}

// nativeTextEditable with its reason: the same cached dry run. Status 1, 0 or MEGAPDF_ERR_ARGUMENT.
JNIEXPORT jdoubleArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeTextEditableReason(JNIEnv* env, jobject, jlong handle, jint objectIndex) {
    auto* p = reinterpret_cast<Page*>(handle);
    megapdf_layout_verdict v{};
    const int status = megapdf_text_editable_reason(p->core, objectIndex, &v);
    return PackLayoutVerdict(env, status, v);
}

// Whether regenerating the page changes how it looks (#139). Status 1, 0 or MEGAPDF_ERR_ARGUMENT.
JNIEXPORT jdoubleArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativePageRegenerationVerdict(JNIEnv* env, jobject, jlong handle) {
    auto* p = reinterpret_cast<Page*>(handle);
    megapdf_layout_verdict v{};
    const int status = megapdf_page_regeneration_verdict(p->core, &v);
    return PackLayoutVerdict(env, status, v);
}

// A cancel flag for a page check started early (#145). Raise may come from any thread.
JNIEXPORT jlong JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeCancelNew(JNIEnv*, jobject) {
    return reinterpret_cast<jlong>(megapdf_cancel_new());
}

JNIEXPORT void JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeCancelRaise(JNIEnv*, jobject, jlong cancel) {
    megapdf_cancel_raise(reinterpret_cast<megapdf_cancel*>(cancel));
}

JNIEXPORT void JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeCancelFree(JNIEnv*, jobject, jlong cancel) {
    megapdf_cancel_free(reinterpret_cast<megapdf_cancel*>(cancel));
}

// The page check run off the engine thread (#145): the core lets go of its lock between the
// dry run's stages. Status 1, 0, MEGAPDF_ERR_CANCELLED or MEGAPDF_ERR_ARGUMENT. The Kotlin side
// keeps the document open until this returns.
JNIEXPORT jdoubleArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativePageRegenerationVerdictCancellable(JNIEnv* env, jobject, jlong handle,
                                                                             jlong cancel) {
    auto* p = reinterpret_cast<Page*>(handle);
    megapdf_layout_verdict v{};
    const int status =
        megapdf_page_regeneration_verdict_cancellable(p->core, reinterpret_cast<const megapdf_cancel*>(cancel), &v);
    return PackLayoutVerdict(env, status, v);
}

// The cached page verdict without running anything (#145). Status 1, 0, MEGAPDF_ERR_NOT_JUDGED
// or MEGAPDF_ERR_ARGUMENT.
JNIEXPORT jdoubleArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativePageRegenerationVerdictCached(JNIEnv* env, jobject, jlong handle) {
    auto* p = reinterpret_cast<Page*>(handle);
    megapdf_layout_verdict v{};
    const int status = megapdf_page_regeneration_verdict_cached(p->core, &v);
    return PackLayoutVerdict(env, status, v);
}

// The verdict behind this thread's latest layout refusal: call straight after the refused call.
JNIEXPORT jdoubleArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeLastLayoutVerdict(JNIEnv* env, jobject) {
    megapdf_layout_verdict v{};
    const int status = megapdf_last_layout_verdict(&v);
    return PackLayoutVerdict(env, status, v);
}

// --- Contract 8: redaction (#173) ---
//
// Marks are the core's own and are never written to the file, so the app draws them and
// nothing here touches the page. Rectangles go over packed, as everywhere else on this
// boundary: [id, l, b, r, t] per mark, PDF points, bottom-left origin.

JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeMarkForRedaction(JNIEnv*, jobject, jlong handle, jdouble left,
                                                            jdouble bottom, jdouble right, jdouble top) {
    auto* p = reinterpret_cast<Page*>(handle);
    megapdf_rect area{left, bottom, right, top};
    int id = -1;
    return megapdf_redaction_mark(p->core, &area, &id) == MEGAPDF_OK ? id : -1;
}

// Marks the text a selection covers, one mark per line, each grown to whole glyphs.
// Returns the ids of the marks it made — empty when the selection covers no text, and the
// caller then marks the rectangle itself. NOT count-then-fill: this call MAKES the marks,
// so asking it for a size first would make them twice.
//
// The ids matter (#329): a mark is an undoable operation, and undo has to be able to name
// the marks a drag made. Room for more lines than a drag can select, and a selection across
// more lines than the buffer holds reads the rest back, exactly as the desktop engine does
// (PdfiumEngine.MarkTextForRedaction).
JNIEXPORT jintArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeMarkTextForRedaction(JNIEnv* env, jobject, jlong handle, jdouble left,
                                                                jdouble bottom, jdouble right, jdouble top) {
    auto* p = reinterpret_cast<Page*>(handle);
    megapdf_rect selection{left, bottom, right, top};
    constexpr size_t kBuffer = 64;
    int ids[kBuffer];
    const size_t made = megapdf_redaction_mark_text(p->core, &selection, ids, kBuffer);
    std::vector<jint> out;
    if (made > 0 && made <= kBuffer) {
        out.assign(ids, ids + made);
    } else if (made > kBuffer) {
        // Marks come back in the order they were made, so the ones this call added are the
        // last `made` of them.
        const size_t total = megapdf_redaction_marks(p->core, nullptr, 0);
        std::vector<megapdf_redaction_area> areas(total);
        const size_t filled = megapdf_redaction_marks(p->core, areas.data(), total);
        for (size_t i = filled > made ? filled - made : 0; i < filled; ++i) {
            out.push_back(static_cast<jint>(areas[i].mark_id));
        }
    }
    jintArray result = env->NewIntArray(static_cast<jsize>(out.size()));
    if (result != nullptr && !out.empty()) {
        env->SetIntArrayRegion(result, 0, static_cast<jsize>(out.size()), out.data());
    }
    return result;
}

JNIEXPORT jdoubleArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeRedactionMarksPacked(JNIEnv* env, jobject, jlong handle) {
    auto* p = reinterpret_cast<Page*>(handle);
    const size_t count = megapdf_redaction_marks(p->core, nullptr, 0);
    std::vector<megapdf_redaction_area> areas(count);
    if (count > 0) megapdf_redaction_marks(p->core, areas.data(), count);
    std::vector<double> packed;
    packed.reserve(count * 5);
    for (const megapdf_redaction_area& a : areas) {
        packed.push_back(a.mark_id);
        packed.push_back(a.bounds.left);
        packed.push_back(a.bounds.bottom);
        packed.push_back(a.bounds.right);
        packed.push_back(a.bounds.top);
    }
    jdoubleArray out = env->NewDoubleArray(static_cast<jsize>(packed.size()));
    if (out != nullptr && !packed.empty()) {
        env->SetDoubleArrayRegion(out, 0, static_cast<jsize>(packed.size()), packed.data());
    }
    return out;
}

JNIEXPORT jboolean JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeMoveRedactionMark(JNIEnv*, jobject, jlong handle, jint markId,
                                                             jdouble left, jdouble bottom, jdouble right,
                                                             jdouble top) {
    auto* p = reinterpret_cast<Page*>(handle);
    megapdf_rect area{left, bottom, right, top};
    return megapdf_redaction_move_mark(p->core, markId, &area) == MEGAPDF_OK ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeRemoveRedactionMark(JNIEnv*, jobject, jlong handle, jint markId) {
    megapdf_redaction_remove_mark(reinterpret_cast<Page*>(handle)->core, markId);
}

JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeRedactionMarkCount(JNIEnv*, jobject, jlong handle) {
    return static_cast<jint>(megapdf_redaction_mark_count(reinterpret_cast<Document*>(handle)->core));
}

JNIEXPORT void JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeClearRedactionMarks(JNIEnv*, jobject, jlong handle) {
    megapdf_redaction_clear(reinterpret_cast<Document*>(handle)->core);
}

// Applies every mark. The result goes back packed, so one call carries the whole report:
//   [status, areas, pages, characters, textRuns, partialRuns, hiddenCopies, images,
//    inlineImages, softMasks, paths, shadings, formXObjects, annotations, formFields,
//    links, outlineEntries, structureEntries, pageLabels, metadataFields, attachments, xfaForms,
//    refusalCount, (pageIndex, reason) per refusal...]
// status is MEGAPDF_OK, or the core's error; a refusal removed NOTHING.
JNIEXPORT jintArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeApplyRedactions(JNIEnv* env, jobject, jlong handle) {
    auto* d = reinterpret_cast<Document*>(handle);
    megapdf_redaction_report* report = nullptr;
    const int status = megapdf_redact_apply(d->core, nullptr, &report);
    megapdf_redaction_counts c{};
    std::vector<jint> packed;
    packed.push_back(status);
    if (report != nullptr) megapdf_redaction_report_counts(report, &c);
    const jint values[21] = {c.areas, c.pages, c.characters, c.text_runs, c.partial_runs, c.hidden_copies,
                             c.images, c.inline_images, c.soft_masks, c.paths, c.shadings, c.form_xobjects,
                             c.annotations, c.form_fields, c.links, c.outline_entries, c.structure_entries,
                             c.page_labels, c.metadata_fields, c.attachments, c.xfa_forms};
    for (jint v : values) packed.push_back(v);
    size_t refusals = 0;
    if (report != nullptr) {
        refusals = megapdf_redaction_refusals(report, nullptr, 0);
        std::vector<megapdf_redaction_refusal> list(refusals);
        if (refusals > 0) megapdf_redaction_refusals(report, list.data(), refusals);
        packed.push_back(static_cast<jint>(refusals));
        for (const megapdf_redaction_refusal& r : list) {
            packed.push_back(r.page_index);
            packed.push_back(r.reason);
        }
        megapdf_redaction_report_free(report);
    } else {
        packed.push_back(0);
    }
    jintArray out = env->NewIntArray(static_cast<jsize>(packed.size()));
    if (out != nullptr && !packed.empty()) {
        env->SetIntArrayRegion(out, 0, static_cast<jsize>(packed.size()), packed.data());
    }
    return out;
}

JNIEXPORT jboolean JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeRedactionPoisoned(JNIEnv*, jobject, jlong handle) {
    return megapdf_redaction_poisoned(reinterpret_cast<Document*>(handle)->core) == 1 ? JNI_TRUE : JNI_FALSE;
}

}  // extern "C"

// --- Contract 9 (#142, #353, #386): document structure and the text/Markdown writers over
// --- it. megapdf_write_text() loads and frees its own megapdf_structure internally
// --- (megapdf_write_text.cpp), so the Markdown export below never touches
// --- nativeStructureLoad/nativeStructureFree; those two are bound only so a future Android
// --- feature can read contract 9's blocks directly, the same pair megapdf_core.h exposes.

extern "C" {

JNIEXPORT jlong JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeStructureLoad(JNIEnv*, jobject, jlong handle, jint firstPage,
                                                         jint pageCount, jint flags) {
    auto* d = reinterpret_cast<Document*>(handle);
    megapdf_structure* s = megapdf_structure_load(d->core, static_cast<int>(firstPage), static_cast<int>(pageCount),
                                                  static_cast<unsigned int>(flags), nullptr);
    return reinterpret_cast<jlong>(s);
}

JNIEXPORT void JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeStructureFree(JNIEnv*, jobject, jlong handle) {
    megapdf_structure_free(reinterpret_cast<megapdf_structure*>(handle));
}

// megapdf_write_text() over a java.io.OutputStream, the same StreamWriter callback nativeSave
// uses above. `options` is packed [keepLines, pageBreak, keepFurniture, fields, heuristicOnly]
// (megapdf_write_options's own fields, in field order) so this call needs no separate JNI
// struct marshalling; null means megapdf_write_text's own defaults (a NULL options pointer).
// No cancel token: like nativeSave/nativeSaveWithSecurity above, a Save-As write is one call
// with no user-visible progress to cancel — unlike the page-regeneration checks, which run
// many times per edit and do expose nativeCancelNew/Raise/Free.
JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeWriteText(JNIEnv* env, jobject, jlong handle, jint firstPage,
                                                     jint pageCount, jint format, jintArray options,
                                                     jobject outputStream) {
    auto* d = reinterpret_cast<Document*>(handle);
    jclass streamClass = env->GetObjectClass(outputStream);
    jmethodID write = env->GetMethodID(streamClass, "write", "([BII)V");
    if (write == nullptr) return MEGAPDF_ERR_ARGUMENT;

    megapdf_write_options wopt{};
    megapdf_write_options* wopt_ptr = nullptr;
    if (options != nullptr) {
        jint packed[5] = {0, 0, 0, 0, 0};
        env->GetIntArrayRegion(options, 0, 5, packed);
        wopt.keep_lines = packed[0];
        wopt.page_break = packed[1];
        wopt.keep_furniture = packed[2];
        wopt.fields = packed[3];
        wopt.heuristic_only = packed[4];
        wopt_ptr = &wopt;
    }

    StreamWriter writer{env, outputStream, write, false};
    const int status = megapdf_write_text(d->core, static_cast<int>(firstPage), static_cast<int>(pageCount), format,
                                          wopt_ptr, WriteToStream, &writer, nullptr);
    if (status >= 0 && writer.failed) return MEGAPDF_ERR_PDFIUM;
    return static_cast<jint>(status);
}

// megapdf_write_text_recognised() (#683): the call above with what the device's recogniser read from
// the scanned pages. The three line arrays are parallel, four doubles a line in `lineBoxes` (left,
// bottom, right, top); null or empty means nothing was read. Returns [status, page...]: the pages
// that are still only a picture. Null with an exception pending when the stream threw.
JNIEXPORT jintArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeWriteTextRecognised(JNIEnv* env, jobject, jlong handle, jint firstPage,
                                                               jint pageCount, jint format, jintArray options,
                                                               jintArray linePages, jobjectArray lineTexts,
                                                               jdoubleArray lineBoxes, jobject outputStream) {
    auto* d = reinterpret_cast<Document*>(handle);
    jclass streamClass = env->GetObjectClass(outputStream);
    jmethodID write = env->GetMethodID(streamClass, "write", "([BII)V");
    if (write == nullptr) return nullptr;

    jint packed[5] = {0, 0, 0, 0, 0};
    if (options != nullptr) env->GetIntArrayRegion(options, 0, 5, packed);
    megapdf_write_options wopt{};
    wopt.keep_lines = packed[0];
    wopt.page_break = packed[1];
    wopt.keep_furniture = packed[2];
    wopt.fields = packed[3];
    wopt.heuristic_only = packed[4];

    int status = MEGAPDF_OK;
    megapdf_recognised* recognised = nullptr;
    const jsize lines = linePages == nullptr ? 0 : env->GetArrayLength(linePages);
    if (lines > 0) {
        if (lineTexts == nullptr || lineBoxes == nullptr || env->GetArrayLength(lineTexts) != lines ||
            env->GetArrayLength(lineBoxes) != lines * 4) {
            status = MEGAPDF_ERR_ARGUMENT;
        } else if ((recognised = megapdf_recognised_new()) == nullptr) {
            status = MEGAPDF_ERR_MEMORY;
        }
        for (jsize i = 0; i < lines && status >= 0; ++i) {
            jint page = 0;
            jdouble box[4] = {0, 0, 0, 0};
            env->GetIntArrayRegion(linePages, i, 1, &page);
            env->GetDoubleArrayRegion(lineBoxes, i * 4, 4, box);
            auto text = static_cast<jstring>(env->GetObjectArrayElement(lineTexts, i));
            if (text == nullptr) continue;
            const jchar* chars = env->GetStringChars(text, nullptr);
            if (chars == nullptr) {
                status = MEGAPDF_ERR_MEMORY;
            } else {
                status = megapdf_recognised_add_line(recognised, page, reinterpret_cast<const unsigned short*>(chars),
                                                     static_cast<size_t>(env->GetStringLength(text)), box[0], box[1],
                                                     box[2], box[3]);
                env->ReleaseStringChars(text, chars);
            }
            env->DeleteLocalRef(text);
        }
    }

    std::vector<int> unread(pageCount > 0 ? static_cast<size_t>(pageCount) : 0);
    size_t unread_count = 0;
    if (status >= 0) {
        StreamWriter writer{env, outputStream, write, false};
        status = megapdf_write_text_recognised(d->core, static_cast<int>(firstPage), static_cast<int>(pageCount), format,
                                               options == nullptr ? nullptr : &wopt, recognised, unread.data(),
                                               unread.size(), &unread_count, WriteToStream, &writer, nullptr);
        if (status >= 0 && writer.failed) status = MEGAPDF_ERR_PDFIUM;
    }
    megapdf_recognised_free(recognised);
    if (env->ExceptionCheck()) return nullptr;   // nothing more may be asked of the VM until Kotlin has seen it

    std::vector<jint> result{static_cast<jint>(status)};
    if (status >= 0) {
        for (size_t i = 0; i < unread_count && i < unread.size(); ++i) result.push_back(unread[i]);
    }
    jintArray out = env->NewIntArray(static_cast<jsize>(result.size()));
    if (out != nullptr) env->SetIntArrayRegion(out, 0, static_cast<jsize>(result.size()), result.data());
    return out;
}

}  // extern "C"

// --- Contract 10: page tools (#174) ---
//
// Rotate, delete, restore, move, insert a blank page, combine pages in from another file and
// extract pages to a new one. Marshalling only, as everywhere on this boundary: the core owns
// the whole policy — which permission bit each call needs, what a delete does to the page's
// form fields, and the refusal when a page's fields sit in a /Parent hierarchy the copy cannot
// carry (MEGAPDF_ERR_FIELDS).
//
// Every call returns the core's own status, negative for a refusal, so the Kotlin side can tell
// "this document does not allow it" from "PDFium refused" from "those pages carry fields that
// cannot come across" and say which in the user's words. Page indices are 0-based, as
// nativeOpenPage's already is.

extern "C" {

// megapdf_page_index(): where this open handle's page stands NOW — it follows its page across a
// move, an insert and an import, and answers -1 once the page is deleted (contract 10). The one
// call here that takes a page handle rather than a document.
JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativePageIndex(JNIEnv*, jobject, jlong handle) {
    return megapdf_page_index(reinterpret_cast<Page*>(handle)->core);
}

JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativePageRotation(JNIEnv*, jobject, jlong handle, jint page) {
    return megapdf_page_rotation(reinterpret_cast<Document*>(handle)->core, static_cast<int>(page));
}

JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativePageRotate(JNIEnv*, jobject, jlong handle, jint page,
                                                      jint quarterTurns) {
    return megapdf_page_rotate(reinterpret_cast<Document*>(handle)->core, static_cast<int>(page),
                               static_cast<int>(quarterTurns));
}

// [status, removedPage]: with `keep` the deleted page is held by the core for an undo
// (megapdf_page_restore consumes it, megapdf_discard_removed_page frees it, and closing the
// document frees any still held), and the second slot carries that handle — 0 without `keep`,
// and 0 whenever the delete itself failed.
JNIEXPORT jlongArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativePageDelete(JNIEnv* env, jobject, jlong handle, jint page,
                                                      jboolean keep) {
    megapdf_removed_page* removed = nullptr;
    const int status = megapdf_page_delete(reinterpret_cast<Document*>(handle)->core, static_cast<int>(page),
                                           keep == JNI_TRUE ? &removed : nullptr);
    const jlong pair[2] = {static_cast<jlong>(status), reinterpret_cast<jlong>(removed)};
    jlongArray out = env->NewLongArray(2);
    if (out == nullptr) {
        // Out of Java heap with the page already deleted: nothing can reach the handle any
        // more, so it is freed here rather than left held until the document closes.
        megapdf_discard_removed_page(removed);
        return nullptr;
    }
    env->SetLongArrayRegion(out, 0, 2, pair);
    return out;
}

JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativePageRestore(JNIEnv*, jobject, jlong handle, jlong removed,
                                                       jint at) {
    return megapdf_page_restore(reinterpret_cast<Document*>(handle)->core,
                                reinterpret_cast<megapdf_removed_page*>(removed), static_cast<int>(at));
}

JNIEXPORT void JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeDiscardRemovedPage(JNIEnv*, jobject, jlong removed) {
    megapdf_discard_removed_page(reinterpret_cast<megapdf_removed_page*>(removed));
}

JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativePageMove(JNIEnv*, jobject, jlong handle, jint from, jint to) {
    return megapdf_page_move(reinterpret_cast<Document*>(handle)->core, static_cast<int>(from),
                             static_cast<int>(to));
}

JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativePageInsertBlank(JNIEnv*, jobject, jlong handle, jint at,
                                                           jdouble width, jdouble height) {
    return megapdf_page_insert_blank(reinterpret_cast<Document*>(handle)->core, static_cast<int>(at),
                                     width, height);
}

// Combine (#174): [status, imported]. `pages` null means every page of the other file; the path
// and the unlock secret cross as NUL-terminated UTF-8 bytes, for the reason nativeOpenFile's do
// (JNI's modified UTF-8 is not the UTF-8 a security handler hashes, and a file name can carry
// anything). The other document stays open inside this one until it closes, so the file it was
// read from must stay readable for that long — on Android the app keeps its cached copy open
// through the core's own handle, which is why the copy's *name* may go at once.
JNIEXPORT jintArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativePagesImport(JNIEnv* env, jobject, jlong handle,
                                                       jbyteArray pathUtf8, jbyteArray unlockUtf8,
                                                       jintArray pages, jint insertAt) {
    jbyte* path = env->GetByteArrayElements(pathUtf8, nullptr);
    jbyte* unlock = unlockUtf8 != nullptr ? env->GetByteArrayElements(unlockUtf8, nullptr) : nullptr;
    std::vector<int> chosen;
    const jsize count = pages != nullptr ? env->GetArrayLength(pages) : 0;
    if (count > 0) {
        chosen.resize(static_cast<size_t>(count));
        env->GetIntArrayRegion(pages, 0, count, reinterpret_cast<jint*>(chosen.data()));
    }
    int imported = 0;
    const int status = megapdf_pages_import(
        reinterpret_cast<Document*>(handle)->core, reinterpret_cast<const char*>(path),
        reinterpret_cast<const char*>(unlock), chosen.empty() ? nullptr : chosen.data(), chosen.size(),
        static_cast<int>(insertAt), &imported);
    if (unlock != nullptr) env->ReleaseByteArrayElements(unlockUtf8, unlock, JNI_ABORT);
    env->ReleaseByteArrayElements(pathUtf8, path, JNI_ABORT);
    const jint pair[2] = {static_cast<jint>(status), static_cast<jint>(imported)};
    jintArray out = env->NewIntArray(2);
    if (out != nullptr) env->SetIntArrayRegion(out, 0, 2, pair);
    return out;
}

// Split (#174): the listed pages as a new PDF at `outPathUtf8`, written with the save
// discipline every platform's save uses — whole file to a sibling temporary name, reopened and
// its page count checked, and only then given the destination's name. `pages` null means every
// page. `cancel` is a megapdf_cancel handle or 0: the core's own flag, so a caller that grows a
// Cancel button later needs nothing new on this side.
JNIEXPORT jint JNICALL
Java_com_megapdf_engine_PdfiumNative_nativePagesExtract(JNIEnv* env, jobject, jlong handle,
                                                        jintArray pages, jbyteArray outPathUtf8,
                                                        jlong cancel) {
    std::vector<int> chosen;
    const jsize count = pages != nullptr ? env->GetArrayLength(pages) : 0;
    if (count > 0) {
        chosen.resize(static_cast<size_t>(count));
        env->GetIntArrayRegion(pages, 0, count, reinterpret_cast<jint*>(chosen.data()));
    }
    jbyte* path = env->GetByteArrayElements(outPathUtf8, nullptr);
    const int status = megapdf_pages_extract(
        reinterpret_cast<Document*>(handle)->core, chosen.empty() ? nullptr : chosen.data(), chosen.size(),
        reinterpret_cast<const char*>(path), reinterpret_cast<const megapdf_cancel*>(cancel));
    env->ReleaseByteArrayElements(outPathUtf8, path, JNI_ABORT);
    return static_cast<jint>(status);
}

// Shrink for email (#593): megapdf_shrink_images_cancellable with the platform's JPEG encoder,
// and progress called back into Kotlin on this thread (the shrink's own, never the engine's).
// [status, considered, replaced]. `cancel` is a megapdf_cancel handle or 0.
JNIEXPORT jintArray JNICALL
Java_com_megapdf_engine_PdfiumNative_nativeShrinkImages(JNIEnv* env, jobject, jlong handle, jlong cancel,
                                                        jobject callbacks) {
    jint values[3] = {MEGAPDF_ERR_ARGUMENT, 0, 0};
    jclass cls = env->GetObjectClass(callbacks);
    jmethodID encode = env->GetMethodID(cls, "encodeJpeg", "([IIII)[B");
    jmethodID progress = encode != nullptr ? env->GetMethodID(cls, "progress", "(II)V") : nullptr;
    env->DeleteLocalRef(cls);
    if (encode != nullptr && progress != nullptr) {
        ShrinkBridge bridge{env, callbacks, encode, progress};
        int counts[MEGAPDF_SHRINK_COUNTS] = {};
        values[0] = megapdf_shrink_images_cancellable(reinterpret_cast<Document*>(handle)->core, ShrinkEncode, ShrinkRelease,
                                                      ShrinkProgress, &bridge, reinterpret_cast<const megapdf_cancel*>(cancel),
                                                      counts, MEGAPDF_SHRINK_COUNTS);
        values[1] = counts[MEGAPDF_SHRINK_CONSIDERED];
        values[2] = counts[MEGAPDF_SHRINK_REPLACED];
    } else {
        env->ExceptionClear();   // the missing method threw NoSuchMethodError
    }
    jintArray out = env->NewIntArray(3);
    if (out != nullptr) env->SetIntArrayRegion(out, 0, 3, values);
    return out;
}

}  // extern "C"
