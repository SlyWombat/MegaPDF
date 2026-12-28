import UIKit
import XCTest
@testable import MegaPDF

/// Find on a scanned page (#676), iOS phase 1: through the real view model with the recogniser
/// scripted, and then once through the real Vision recogniser on a page drawn for the purpose.
@MainActor
final class ScanSearchTests: XCTestCase {

    // MARK: - a document with no text on any page, opened the way the app opens one

    private func scanPDF(pageSizes: [CGSize]) -> Data {
        var pdf = "%PDF-1.4\n"
        var offsets: [Int] = []
        func add(_ body: String) {
            offsets.append(pdf.utf8.count)
            pdf += "\(offsets.count) 0 obj\n\(body)\nendobj\n"
        }
        let kids = (0..<pageSizes.count).map { "\(3 + $0 * 2) 0 R" }.joined(separator: " ")
        add("<< /Type /Catalog /Pages 2 0 R >>")
        add("<< /Type /Pages /Kids [\(kids)] /Count \(pageSizes.count) >>")
        for (index, size) in pageSizes.enumerated() {
            add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 \(Int(size.width)) \(Int(size.height))] "
                + "/Contents \(4 + index * 2) 0 R >>")
            // A filled rectangle and no text object: a page with something on it and no text layer.
            let content = "0.9 g 20 20 100 100 re f"
            add("<< /Length \(content.utf8.count) >>\nstream\n\(content)\nendstream")
        }
        let xref = pdf.utf8.count
        pdf += "xref\n0 \(offsets.count + 1)\n0000000000 65535 f \n"
        for offset in offsets { pdf += String(format: "%010d 00000 n \n", offset) }
        pdf += "trailer\n<< /Size \(offsets.count + 1) /Root 1 0 R >>\nstartxref\n\(xref)\n%%EOF\n"
        return Data(pdf.utf8)
    }

    private let sizes = [CGSize(width: 300, height: 400), CGSize(width: 400, height: 420),
                         CGSize(width: 500, height: 440), CGSize(width: 600, height: 460)]

    private func openModel() async throws -> (ViewerModel, URL) {
        let url = FileManager.default.temporaryDirectory
            .appendingPathComponent("scan-search-\(UUID().uuidString).pdf")
        try scanPDF(pageSizes: sizes).write(to: url)
        let model = ViewerModel()
        model.openPicked(url: url)
        try await ModelOpening.waitForTheDocument(model)
        return (model, url)
    }

    private func waitUntil(_ what: String, timeout: TimeInterval = 15,
                           _ condition: @MainActor () -> Bool) async throws {
        let deadline = Date().addingTimeInterval(timeout)
        while !condition() {
            if Date() > deadline { XCTFail("timed out waiting for: \(what)"); throw CancellationError() }
            try await Task.sleep(nanoseconds: 20_000_000)
        }
    }

    /// Counts what the model asks the recogniser to read, and answers "invoice N" for page N.
    private final class ScriptedReader {
        var reads: [Int] = []
        func read(_ index: Int) -> OcrPage {
            reads.append(index)
            let text = "invoice \(index + 1)"
            return OcrPage(lines: [OcrLine(text: text, words: [
                OcrWord(range: 0..<7, rect: PdfRect(left: 10, bottom: 10, right: 70, top: 30)),
                OcrWord(range: 8..<9, rect: PdfRect(left: 80, bottom: 10, right: 90, top: 30))])])
        }
    }

    private func scripted(_ model: ViewerModel) -> ScriptedReader {
        let reader = ScriptedReader()
        model.pageHasText = { _, _ in false }
        model.recognisePage = { _, index in reader.read(index) }
        return reader
    }

    // MARK: - through the model

    func testAScanIsReadOnceAndFoundFromWhatWasReadAfterwards() async throws {
        let (model, url) = try await openModel()
        defer { try? FileManager.default.removeItem(at: url); model.close() }
        let reader = scripted(model)

        model.search(term: "invoice", debounce: false)
        try await waitUntil("every page is found") { model.searchMatches.count == 4 && !model.isSearching }
        XCTAssertTrue(model.searchMatches.allSatisfy(\.fromScan), "and each says it was read, not written")
        XCTAssertEqual(reader.reads.sorted(), [0, 1, 2, 3])

        model.search(term: "invoice 3", debounce: false)
        try await waitUntil("a narrower term") { model.searchMatches.count == 1 && !model.isSearching }
        XCTAssertEqual(model.searchMatches.first?.pageIndex, 2)
        XCTAssertEqual(reader.reads.count, 4, "the second search read nothing: it used the cache")
    }

    func testAPageWithATextLayerIsNeverRead() async throws {
        let (model, url) = try await openModel()
        defer { try? FileManager.default.removeItem(at: url); model.close() }
        let reader = scripted(model)
        model.pageHasText = { _, _ in true }

        model.search(term: "invoice", debounce: false)
        try await waitUntil("the scan finishes") { !model.isSearching && model.busy.strip == nil }
        XCTAssertTrue(reader.reads.isEmpty, "Find already works on a page with a text layer")
        XCTAssertTrue(model.searchMatches.isEmpty)
    }

    func testWhatWasReadFollowsAMoveAndIsNotReadAgain() async throws {
        let (model, url) = try await openModel()
        defer { try? FileManager.default.removeItem(at: url); model.close() }
        let reader = scripted(model)
        model.search(term: "invoice", debounce: false)
        try await waitUntil("every page is read") { model.searchMatches.count == 4 && !model.isSearching }

        model.movePage(from: 0, to: 2)
        try await waitUntil("the move lands") { model.pageSizes.map { Int($0.width) } == [400, 500, 300, 600] }

        model.search(term: "invoice 1", debounce: false)
        try await waitUntil("the hit is found") { model.searchMatches.count == 1 && !model.isSearching }
        XCTAssertEqual(model.searchMatches.first?.pageIndex, 2,
                       "invoice 1 went with its page; text left behind would be on the wrong one")
        XCTAssertEqual(reader.reads.count, 4, "a move reads nothing again")
    }

    func testADeletedPageIsGoneAndTheRestAreNotReadAgain() async throws {
        let (model, url) = try await openModel()
        defer { try? FileManager.default.removeItem(at: url); model.close() }
        let reader = scripted(model)
        model.search(term: "invoice", debounce: false)
        try await waitUntil("every page is read") { model.searchMatches.count == 4 && !model.isSearching }

        model.deletePages([1])
        try await waitUntil("the delete lands") { model.pageSizes.count == 3 }
        model.search(term: "invoice 2", debounce: false)
        try await waitUntil("the search ends") { !model.isSearching }
        XCTAssertTrue(model.searchMatches.isEmpty, "page 2 left with its text")
        model.search(term: "invoice 3", debounce: false)
        try await waitUntil("page 3's text is found where it now stands") {
            model.searchMatches.first?.pageIndex == 1
        }
        XCTAssertEqual(reader.reads.count, 4)
    }

    func testNothingReadIsKeptOnceTheDocumentIsClosed() async throws {
        let (model, url) = try await openModel()
        defer { try? FileManager.default.removeItem(at: url) }
        _ = scripted(model)
        model.search(term: "invoice", debounce: false)
        try await waitUntil("every page is read") { model.searchMatches.count == 4 && !model.isSearching }
        XCTAssertFalse(model.ocrCache.isEmpty)

        model.close()
        XCTAssertTrue(model.ocrCache.isEmpty, "recognised text lives and dies with the open document")
    }

    // MARK: - the real recogniser

    /// A page that is only a picture of text, which is what a scan is: drawn at a known place so
    /// the hit's rectangle can be checked against where the words really are.
    private func scannedPage() -> Data {
        let page = CGRect(x: 0, y: 0, width: 612, height: 792)
        let image = UIGraphicsImageRenderer(size: page.size).image { context in
            UIColor.white.setFill()
            context.fill(page)
            let attributes: [NSAttributedString.Key: Any] = [
                .font: UIFont.systemFont(ofSize: 44, weight: .regular), .foregroundColor: UIColor.black]
            NSString(string: "Invoice number 4821").draw(at: CGPoint(x: 72, y: 100), withAttributes: attributes)
            NSString(string: "Total due on receipt").draw(at: CGPoint(x: 72, y: 300), withAttributes: attributes)
        }
        return UIGraphicsPDFRenderer(bounds: page).pdfData { context in
            context.beginPage()
            image.draw(in: page)
        }
    }

    func testVisionReadsAPageThatIsOnlyAPictureAndSaysWhereTheWordIs() async throws {
        let engine = PdfEngine.shared
        let doc = try await engine.open(scannedPage())
        defer { Task { await engine.close(doc) } }

        let hasText = await engine.pageHasTextLayer(doc, index: 0)
        XCTAssertFalse(hasText, "a picture of text has no text layer: that is the trigger")
        let direct = try await engine.search(doc, pageIndex: 0, term: "invoice")
        XCTAssertTrue(direct.isEmpty, "the engine's own search finds nothing on a scan")

        let recognised = await engine.recognise(doc, index: 0)
        let read = try XCTUnwrap(recognised)
        let hits = read.matches(of: "invoice")
        XCTAssertEqual(hits.count, 1, "the words read were: \(read.lines.map(\.text))")
        let rect = try XCTUnwrap(hits.first?.rects.first)
        // Drawn at x=72, 100 points from the top of a 792-point page, 44 pt type: the word's top
        // edge is near 792 - 100 = 692 in PDF space, and it starts near x = 72.
        XCTAssertEqual(rect.left, 72, accuracy: 20)
        XCTAssertEqual(rect.top, 692, accuracy: 30)
        XCTAssertGreaterThan(rect.right - rect.left, 100, "wider than a letter, narrower than the page")
        XCTAssertLessThan(rect.right - rect.left, 300)
    }

    /// A scan with a text box laid over it (#676): Find must hit the box **and** the scan, once
    /// each. The box is not a text layer, so the scan is still read; and the recogniser sees the
    /// box in the picture it reads, so its copy of the same words must not be shown twice.
    func testASearchHitsBothTheTextBoxAddedOverAScanAndTheScan() async throws {
        let url = FileManager.default.temporaryDirectory
            .appendingPathComponent("scan-box-\(UUID().uuidString).pdf")
        try scannedPage().write(to: url)
        let model = ViewerModel()
        model.openPicked(url: url)
        try await ModelOpening.waitForTheDocument(model)
        defer { try? FileManager.default.removeItem(at: url); model.close() }
        let doc = try XCTUnwrap(model.document)
        try await PdfEngine.shared.addTextBox(doc, pageIndex: 0, text: "Invoice addendum",
                                              fontSize: 36, x: 72, y: 560)

        let hasText = await PdfEngine.shared.pageHasTextLayer(doc, index: 0)
        XCTAssertFalse(hasText, "a text box the person added is not a text layer")

        model.search(term: "invoice", debounce: false)
        // The real recogniser's first read in a fresh simulator loads Vision's model on the CPU:
        // measured 8.4 s at 150 dpi and 15-20 s at 200 on the Mac mini (2026-10-18, five fresh
        // simulators), against 2.3 s once warm at either. Hosted runners are slower: this test took
        // 9.5-31.8 s in the passing runs of 2026-10-19 and timed out at 60 s in run 39265423233, where
        // the French Vision test, which has no deadline, took 63.5 s and passed. CI makes a fresh
        // simulator for every job, so this wait is sized for the slowest cold read seen with room to
        // spare; it is here to catch a hang, not to time the read.
        try await waitUntil("the search ends", timeout: 180) { !model.isSearching && model.busy.strip == nil }
        let hits = model.searchMatches
        XCTAssertEqual(hits.count, 2, "the box once and the scan once; got \(hits.map(\.fromScan))")
        XCTAssertEqual(hits.filter(\.fromScan).count, 1, "only the scan's own hit is marked as read")
        XCTAssertEqual(hits.filter { !$0.fromScan }.count, 1, "the box is found as ordinary text")
        XCTAssertEqual(hits.first?.fromScan, true, "reading order: the scan line is higher on the page, the box second")
    }

    private func scan(of lines: [String]) -> Data {
        let page = CGRect(x: 0, y: 0, width: 612, height: 792)
        let image = UIGraphicsImageRenderer(size: page.size).image { context in
            UIColor.white.setFill()
            context.fill(page)
            let attributes: [NSAttributedString.Key: Any] = [
                .font: UIFont.systemFont(ofSize: 40), .foregroundColor: UIColor.black]
            for (index, line) in lines.enumerated() {
                NSString(string: line).draw(at: CGPoint(x: 60, y: 100 + 120 * index), withAttributes: attributes)
            }
        }
        return UIGraphicsPDFRenderer(bounds: page).pdfData { context in
            context.beginPage()
            image.draw(in: page)
        }
    }

    /// The app ships in French and its documents are in whatever language their authors wrote.
    func testVisionReadsAFrenchPageWithItsAccents() async throws {
        let engine = PdfEngine.shared
        let doc = try await engine.open(scan(of: ["Facture numéro 4821", "Montant à payer avant échéance"]))
        defer { Task { await engine.close(doc) } }
        let recognised = await engine.recognise(doc, index: 0)
        let read = try XCTUnwrap(recognised)
        let words = read.lines.map(\.text).joined(separator: " | ")
        XCTAssertEqual(read.matches(of: "facture").count, 1, "read: \(words)")
        XCTAssertEqual(read.matches(of: "échéance").count, 1, "accents survive: \(words)")
        XCTAssertEqual(read.matches(of: "à payer").count, 1, "read: \(words)")
    }

    func testABlankSheetIsReadAsEmptyWithoutBeingSentToTheRecogniser() async throws {
        let engine = PdfEngine.shared
        let doc = try await engine.open(scan(of: []))
        defer { Task { await engine.close(doc) } }
        let image = try await engine.render(doc, index: 0, pixelWidth: 600, pixelHeight: 800)
        XCTAssertTrue(PdfEngine.isBlank(image))
        let recognised = await engine.recognise(doc, index: 0)
        let read = try XCTUnwrap(recognised, "a blank page is a read page, not a failure")
        XCTAssertTrue(read.lines.isEmpty)
    }

    func testAPageWithTextOnItIsNotBlank() async throws {
        let engine = PdfEngine.shared
        let doc = try await engine.open(scan(of: ["Invoice"]))
        defer { Task { await engine.close(doc) } }
        let image = try await engine.render(doc, index: 0, pixelWidth: 918, pixelHeight: 1188)
        XCTAssertFalse(PdfEngine.isBlank(image))
    }

    // MARK: - Export as Markdown reads the scanned pages (#683)

    /// Pages that are each only a picture, the shape the core offers to read: an image XObject
    /// drawn on the page and no text. (The filled rectangle of `scanPDF` is not one: the core
    /// never offers a page with no picture on it, D4.)
    private func pictureScanPDF(pages: Int) -> Data {
        var pdf = "%PDF-1.4\n"
        var offsets: [Int] = []
        func add(_ body: String) {
            offsets.append(pdf.utf8.count)
            pdf += "\(offsets.count) 0 obj\n\(body)\nendobj\n"
        }
        let kids = (0..<pages).map { "\(3 + $0 * 3) 0 R" }.joined(separator: " ")
        add("<< /Type /Catalog /Pages 2 0 R >>")
        add("<< /Type /Pages /Kids [\(kids)] /Count \(pages) >>")
        for index in 0..<pages {
            add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 400] "
                + "/Resources << /XObject << /Im0 \(5 + index * 3) 0 R >> >> /Contents \(4 + index * 3) 0 R >>")
            let content = "q 200 0 0 200 50 100 cm /Im0 Do Q"
            add("<< /Length \(content.utf8.count) >>\nstream\n\(content)\nendstream")
            add("<< /Type /XObject /Subtype /Image /Width 2 /Height 2 /ColorSpace /DeviceGray "
                + "/BitsPerComponent 8 /Filter /ASCIIHexDecode /Length 9 >>\nstream\n00FF00FF>\nendstream")
        }
        let xref = pdf.utf8.count
        pdf += "xref\n0 \(offsets.count + 1)\n0000000000 65535 f \n"
        for offset in offsets { pdf += String(format: "%010d 00000 n \n", offset) }
        pdf += "trailer\n<< /Size \(offsets.count + 1) /Root 1 0 R >>\nstartxref\n\(xref)\n%%EOF\n"
        return Data(pdf.utf8)
    }

    private func openPictureScan(pages: Int = 3) async throws -> (ViewerModel, URL) {
        let url = FileManager.default.temporaryDirectory
            .appendingPathComponent("scan-export-\(UUID().uuidString).pdf")
        try pictureScanPDF(pages: pages).write(to: url)
        let model = ViewerModel()
        model.openPicked(url: url)
        try await ModelOpening.waitForTheDocument(model)
        return (model, url)
    }

    private func staged(_ url: URL?) throws -> String {
        let url = try XCTUnwrap(url, "an export was staged for the exporter")
        return String(decoding: try Data(contentsOf: url), as: UTF8.self)
    }

    private let readNote = "is a scanned image, read by text recognition: the text may contain mistakes]*"

    func testExportOffersToReadTheScannedPagesAndQuotesWhatWasRead() async throws {
        let (model, url) = try await openPictureScan()
        defer { try? FileManager.default.removeItem(at: url); model.close() }
        let reader = scripted(model)

        let direct = await model.exportMarkdownFile(named: "scan.pdf")
        XCTAssertNil(direct, "nothing goes to the exporter before the question is answered")
        let offer = try XCTUnwrap(model.readScansOffer, "the export offers to read the scanned pages")
        XCTAssertEqual(offer.pages, [0, 1, 2])
        XCTAssertTrue(reader.reads.isEmpty, "asking reads nothing")

        model.readScansOffer = nil
        let text = try staged(await model.finishMarkdownExportPreparation(offer: offer, read: true))
        XCTAssertEqual(reader.reads, [0, 1, 2])
        for page in 1...3 {
            XCTAssertTrue(text.contains("*[Page \(page) \(readNote)"), "page \(page)'s note:\n\(text)")
            XCTAssertTrue(text.contains("> invoice \(page)"), "page \(page)'s text, quoted:\n\(text)")
        }
        XCTAssertNil(model.busy.strip, "the strip is gone once the export is staged")
    }

    func testExportReadsScansThroughTheCache() async throws {
        let (model, url) = try await openPictureScan()
        defer { try? FileManager.default.removeItem(at: url); model.close() }
        let reader = scripted(model)
        model.search(term: "invoice", debounce: false)
        try await waitUntil("Find reads every page") { model.searchMatches.count == 3 && !model.isSearching }
        XCTAssertEqual(reader.reads.sorted(), [0, 1, 2])

        _ = await model.exportMarkdownFile(named: "scan.pdf")
        let offer = try XCTUnwrap(model.readScansOffer)
        model.readScansOffer = nil
        let text = try staged(await model.finishMarkdownExportPreparation(offer: offer, read: true))
        XCTAssertEqual(reader.reads.count, 3, "the export used what Find had read: nothing was read twice")
        XCTAssertTrue(text.contains("> invoice 2"), text)
    }

    func testExportWithoutReadingIsTheExportAsItWas() async throws {
        let (model, url) = try await openPictureScan()
        defer { try? FileManager.default.removeItem(at: url); model.close() }
        let reader = scripted(model)

        _ = await model.exportMarkdownFile(named: "scan.pdf")
        let offer = try XCTUnwrap(model.readScansOffer)
        model.readScansOffer = nil
        let prepared = await model.finishMarkdownExportPreparation(offer: offer, read: false)
        let exported = try XCTUnwrap(prepared)

        let engine = PdfEngine.shared
        let doc = try await engine.open(try pictureScanPDF(pages: 3))
        let today = try await engine.writeText(doc, format: .markdown)
        await engine.close(doc)
        XCTAssertEqual(try Data(contentsOf: exported), today, "declined, the bytes are today's export, byte for byte")
        XCTAssertTrue(reader.reads.isEmpty, "and nothing was read")
    }

    func testStopWhileReadingExportsNothingAndKeepsWhatWasRead() async throws {
        let (model, url) = try await openPictureScan()
        defer { try? FileManager.default.removeItem(at: url); model.close() }
        let reader = scripted(model)
        model.recognisePage = { _, index in
            // Stop pressed while the first page is being read.
            if reader.reads.isEmpty { model.busy.requestStop() }
            return reader.read(index)
        }

        _ = await model.exportMarkdownFile(named: "scan.pdf")
        let offer = try XCTUnwrap(model.readScansOffer)
        model.readScansOffer = nil
        let stopped = await model.finishMarkdownExportPreparation(offer: offer, read: true)
        XCTAssertNil(stopped, "a Stop exports nothing")
        XCTAssertEqual(reader.reads, [0], "and reads no further")
        XCTAssertNil(model.statusMessage, "a Stop says nothing, as an extract's does")
        XCTAssertNil(model.busy.strip)

        // Again, to the end: the page read before the Stop is not read twice.
        _ = await model.exportMarkdownFile(named: "scan.pdf")
        let again = try XCTUnwrap(model.readScansOffer)
        model.readScansOffer = nil
        let text = try staged(await model.finishMarkdownExportPreparation(offer: again, read: true))
        XCTAssertEqual(reader.reads, [0, 1, 2])
        XCTAssertTrue(text.contains("> invoice 1"), text)
    }

    func testCancellingTheOfferExportsNothing() async throws {
        let (model, url) = try await openPictureScan(pages: 1)
        defer { try? FileManager.default.removeItem(at: url); model.close() }
        let reader = scripted(model)
        _ = await model.exportMarkdownFile(named: "scan.pdf")
        XCTAssertEqual(model.readScansOffer?.pages, [0])
        model.cancelReadScans()
        XCTAssertNil(model.readScansOffer)
        XCTAssertTrue(reader.reads.isEmpty)
        XCTAssertNil(model.statusMessage)
    }

    /// The whole path with the device's own recogniser, nothing scripted: a page that is a picture
    /// of two lines of text is offered, read by Vision, and quoted in the export under the note,
    /// each line its own paragraph because of the gap between them.
    func testARealScanIsReadByVisionIntoTheExport() async throws {
        let url = FileManager.default.temporaryDirectory
            .appendingPathComponent("scan-vision-export-\(UUID().uuidString).pdf")
        try scannedPage().write(to: url)
        let model = ViewerModel()
        model.openPicked(url: url)
        try await ModelOpening.waitForTheDocument(model)
        defer { try? FileManager.default.removeItem(at: url); model.close() }

        _ = await model.exportMarkdownFile(named: "scan.pdf")
        let offer = try XCTUnwrap(model.readScansOffer)
        XCTAssertEqual(offer.pages, [0])
        model.readScansOffer = nil
        let text = try staged(await model.finishMarkdownExportPreparation(offer: offer, read: true))
        XCTAssertTrue(text.contains("*[Page 1 \(readNote)"), text)
        let quoted = text.split(separator: "\n").filter { $0.hasPrefix("> ") }
        XCTAssertTrue(quoted.contains { $0.contains("4821") }, text)
        XCTAssertTrue(quoted.contains { $0.contains("receipt") }, text)
        XCTAssertTrue(text.contains("\n>\n"), "two paragraphs, a line holding only > between them:\n\(text)")
    }

    func testAPageWithNoPictureIsNeverOffered() async throws {
        // `scanPDF`'s pages have a drawing and no text, but no picture: the core does not call
        // them scanned, so the export goes straight to the exporter, as it always has.
        let (model, url) = try await openModel()
        defer { try? FileManager.default.removeItem(at: url); model.close() }
        let reader = scripted(model)
        let exported = await model.exportMarkdownFile(named: "scan.pdf")
        XCTAssertNotNil(exported)
        XCTAssertNil(model.readScansOffer)
        XCTAssertTrue(reader.reads.isEmpty)
        model.finishMarkdownExport(saved: false)
    }
}
