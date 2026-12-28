import SwiftUI

/// Export as Markdown on a document with pages that are only a scanned picture (#683): before the
/// exporter opens, offer to read those pages with the device's text recognition and quote what was
/// read in the export. Reading is on by default (Dave, 2026-10-21); the footer says how many pages
/// that is and roughly how long it takes. The same offer as Android's bottom sheet, in a form.
///
/// The exporter is presented from this sheet's `onDismiss` in `ViewerView`, never from its
/// button: presenting one while a sheet is still animating away fails silently (#589's family).
struct ReadScansSheet: View {
    let pageCount: Int
    let onExport: (_ read: Bool) -> Void
    let onCancel: () -> Void

    @State private var read = true

    var body: some View {
        NavigationStack {
            Form {
                Section {
                    Toggle("Read scanned pages", isOn: $read)
                        .accessibilityIdentifier("readScansToggle")
                } footer: {
                    // Two literals, not a ternary, so the catalogue sees both.
                    if pageCount == 1 {
                        Text("One page is a scanned image with no text. Text recognition can read it on this device, in about a second. The text may contain mistakes.")
                    } else {
                        Text("\(pageCount) pages are scanned images with no text. Text recognition can read them on this device, about a second a page. The text may contain mistakes.")
                    }
                }
            }
            .navigationTitle("Export as Markdown")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Cancel", action: onCancel)
                        .accessibilityIdentifier("readScansCancel")
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button("Export") { onExport(read) }
                        .accessibilityIdentifier("readScansExport")
                }
            }
        }
        .presentationDetents([.medium, .large])
    }
}
