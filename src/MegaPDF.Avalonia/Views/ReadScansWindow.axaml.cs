using Avalonia.Controls;
using MegaPDF.Avalonia.ViewModels;

namespace MegaPDF.Avalonia.Views;

/// <summary>
/// Asks, after the file is chosen, whether a Markdown export should read the scanned pages first
/// (#683). Escape, Cancel or closing the window exports nothing.
/// </summary>
public partial class ReadScansWindow : Window
{
    internal ReadScansAnswer Answer { get; private set; } = ReadScansAnswer.Cancel;

    /// <summary>For the XAML loader and the previewer.</summary>
    public ReadScansWindow() : this(1) { }

    internal ReadScansWindow(int scannedPages)
    {
        InitializeComponent();
        BodyText.Text = scannedPages == 1 ? Strings.ReadScansBodyOne : Strings.ReadScansBodyMany(scannedPages);

        CancelButton.Click += (_, _) => Close();
        WithoutReadingButton.Click += (_, _) => CloseWith(ReadScansAnswer.WithoutReading);
        ReadButton.Click += (_, _) => CloseWith(ReadScansAnswer.Read);
    }

    private void CloseWith(ReadScansAnswer answer)
    {
        Answer = answer;
        Close();
    }
}
