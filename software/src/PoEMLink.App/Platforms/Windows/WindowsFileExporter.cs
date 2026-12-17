using Windows.Storage;
using Windows.Storage.Pickers;

namespace PoEMLink.App.Platforms.Windows
{
  /// <summary>
  /// Windows 版の記録の書き出し。
  /// Windows の共有の画面には「フォルダに保存」が無いので、iPhone・Android のような
  /// 共有ではなく「名前を付けて保存」の画面で保存先を選んでもらう。
  /// </summary>
  public static class WindowsFileExporter
  {
    /// <summary>
    /// 保存先を選ぶ画面を開き、選ばれた場所にテキストを書く。
    /// 取り消されたら false。最初はデスクトップを開く。
    /// </summary>
    public static async Task<bool> SaveTextAsync(string suggestedName, string text, System.Text.Encoding encoding)
    {
      var picker = new FileSavePicker
      {
        SuggestedStartLocation = PickerLocationId.Desktop,
        SuggestedFileName = Path.GetFileNameWithoutExtension(suggestedName),
      };
      picker.FileTypeChoices.Add("CSV ファイル", new List<string> { ".csv" });

      // パッケージにしないアプリ (WindowsPackageType=None) では、画面の持ち主の
      // ウィンドウを結び付けないと、ピッカーを開くときに例外になる。
      var window = Application.Current?.Windows.FirstOrDefault()?.Handler?.PlatformView as Microsoft.UI.Xaml.Window
        ?? throw new InvalidOperationException("ウィンドウが見つかりません");
      nint hwnd = WinRT.Interop.WindowNative.GetWindowHandle(window);
      WinRT.Interop.InitializeWithWindow.Initialize(picker, hwnd);

      StorageFile? file = await picker.PickSaveFileAsync();
      if (file == null) return false;

      // BOM を付けるため、文字列ではなくバイト列で書く (Excel で文字化けしないように)
      byte[] bytes = encoding.GetPreamble().Concat(encoding.GetBytes(text)).ToArray();
      await FileIO.WriteBytesAsync(file, bytes);
      return true;
    }
  }
}
