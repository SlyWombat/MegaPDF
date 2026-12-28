namespace MegaPDF.Avalonia.ViewModels;

/// <summary>What to do about the scanned pages of a Markdown export (#683).</summary>
public enum ReadScansAnswer
{
    /// <summary>Read them first and put the text in the export.</summary>
    Read,
    /// <summary>Export what the document's own text gives, as before.</summary>
    WithoutReading,
    /// <summary>Export nothing.</summary>
    Cancel,
}
