using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.IO.Pipes;
using System.Linq;
using System.Runtime.InteropServices;
using System.Threading;
using System.Windows;
using System.Windows.Interop;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Threading;
using Microsoft.VisualStudio;
using Microsoft.VisualStudio.Shell;
using Task = System.Threading.Tasks.Task;

namespace CodeBase.Tests
{
    /// <summary>
    /// Pictures from the inside: on a desktop that is not shown WPF does not draw into its windows, so there is nothing
    /// for PrintWindow to copy. Here WPF draws a window into a picture instead. Drive asks over a pipe; that also works
    /// while a dialog is open. Parts that are not WPF stay empty.
    /// </summary>
    [PackageRegistration(UseManagedResourcesOnly = true, AllowsBackgroundLoading = true)]
    [Guid("e0a5c1de-5b1e-4c7a-9d39-2c1f5a3e7b10")]
    [ProvideAutoLoad(VSConstants.UICONTEXT.ShellInitialized_string, PackageAutoLoadFlags.BackgroundLoad)]
    public sealed class EyesPackage : AsyncPackage
    {
        private const int ShortestBlock = 30;
        private static readonly List<string> blocks = new List<string>();

        protected override async Task InitializeAsync(CancellationToken cancellationToken, IProgress<ServiceProgressData> progress)
        {
            await JoinableTaskFactory.SwitchToMainThreadAsync(cancellationToken);
            Dispatcher dispatcher = Dispatcher.CurrentDispatcher;
            new Thread(() => Serve(dispatcher)) { IsBackground = true, Name = "CodeBase tests: eyes" }.Start();
            new Thread(() => Watch(dispatcher)) { IsBackground = true, Name = "CodeBase tests: blocks" }.Start();
        }

        /// <summary>Knocks at the main thread all the time and notes when it takes long to answer.</summary>
        private static void Watch(Dispatcher dispatcher)
        {
            var clock = new Stopwatch();
            while (!dispatcher.HasShutdownStarted)
            {
                clock.Restart();
                try
                {
#pragma warning disable VSTHRD001 // the time that it takes is what is wanted
                    dispatcher.Invoke(() => { }, DispatcherPriority.Send);
#pragma warning restore VSTHRD001
                }
                catch (OperationCanceledException)
                {
                    return; // Visual Studio ends
                }
                if (clock.ElapsedMilliseconds >= ShortestBlock)
                {
                    lock (blocks)
                    {
                        blocks.Add($"{DateTime.Now.AddMilliseconds(-clock.ElapsedMilliseconds):HH:mm:ss.fff} {clock.ElapsedMilliseconds} ms");
                    }
                }
                Thread.Sleep(2);
            }
        }

        /// <summary>When the main thread was busy since the last question, and how long.</summary>
        private static string TakeBlocks()
        {
            lock (blocks)
            {
                string all = blocks.Count > 0 ? string.Join("; ", blocks) : "none";
                blocks.Clear();
                return all;
            }
        }

        /// <summary>A question is one line, "file|part of the title", or "file|*" for WPF that sits in another
        /// window, like an options page; "theme|name"; "blocks|". The answer is one line, too.</summary>
        private static void Serve(Dispatcher dispatcher)
        {
            while (true)
            {
                using (var pipe = new NamedPipeServerStream("CbmEyes" + Process.GetCurrentProcess().Id))
                {
                    pipe.WaitForConnection();
                    try
                    {
                        var reader = new StreamReader(pipe);
                        var writer = new StreamWriter(pipe) { AutoFlush = true };
                        string[] question = reader.ReadLine().Split('|');
                        if (question[0] == "blocks")
                        {
                            writer.WriteLine(TakeBlocks());
                            pipe.WaitForPipeDrain();
                            continue;
                        }
#pragma warning disable VSTHRD001, VSTHRD010 // has to work inside of a modal dialog, too
                        writer.WriteLine(dispatcher.Invoke(() => question[0] == "theme" ? SetTheme(question[1]) : Draw(question[0], question[1]), DispatcherPriority.ApplicationIdle));
#pragma warning restore VSTHRD001, VSTHRD010
                        pipe.WaitForPipeDrain();
                    }
                    catch (IOException)
                    {
                        // Drive has gone.
                    }
                }
            }
        }

        /// <summary>Takes the first theme with this text in its name; gives back all names. The service has no public type.</summary>
        private static string SetTheme(string wanted)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            try
            {
                Type Find(string name) => AppDomain.CurrentDomain.GetAssemblies()
                    .Select(a => a.GetType("Microsoft.Internal.VisualStudio.Shell.Interop." + name)).First(t => t != null);
                Type type = Find("IVsColorThemeService"), themeType = Find("IVsColorTheme");
                object service = GetGlobalService(Find("SVsColorThemeService"));
                object themes = type.GetProperty("Themes").GetValue(service);
                Type list = type.GetProperty("Themes").PropertyType;
                int count = (int)list.GetProperty("Count").GetValue(themes);
                string names = "";
                bool found = wanted == "";
                for (int i = 0; i < count; i++)
                {
                    object theme = list.GetMethod("get_Item").Invoke(themes, new object[] { i });
                    string name = (string)themeType.GetProperty("Name").GetValue(theme);
                    names += name + "; ";
                    if (!found && name.IndexOf(wanted, StringComparison.OrdinalIgnoreCase) >= 0)
                    {
                        found = true;
                        themeType.GetMethod("Apply").Invoke(theme, null);
                    }
                }
                return names;
            }
            catch (Exception e)
            {
                return e.GetType().Name + ": " + e.Message + " " + e.InnerException?.Message;
            }
        }

        private static string Draw(string file, string title)
        {
            try
            {
                FrameworkElement[] all = PresentationSource.CurrentSources.OfType<HwndSource>()
                    .Select(s => s.RootVisual).OfType<FrameworkElement>()
                    .Where(w => w.IsVisible && w.ActualWidth > 60 && w.ActualHeight > 30).ToArray();
                FrameworkElement window = title == "*"
                    ? all.LastOrDefault(w => !(w is Window))
                    : all.OfType<Window>().LastOrDefault(w => (w.Title ?? "").IndexOf(title, StringComparison.OrdinalIgnoreCase) >= 0);
                if (window == null)
                {
                    return "no such window";
                }
                DpiScale dpi = VisualTreeHelper.GetDpi(window);
                var size = new Rect(0, 0, window.ActualWidth, window.ActualHeight);
                var drawing = new DrawingVisual();
                using (DrawingContext context = drawing.RenderOpen())
                {
                    context.DrawRectangle((window as Window)?.Background ?? SystemColors.ControlBrush, null, size);
                    context.DrawRectangle(new VisualBrush(window) { Stretch = Stretch.None, ViewboxUnits = BrushMappingMode.Absolute, Viewbox = size }, null, size);
                }
                var picture = new RenderTargetBitmap((int)Math.Ceiling(size.Width * dpi.DpiScaleX), (int)Math.Ceiling(size.Height * dpi.DpiScaleY),
                                                     dpi.PixelsPerInchX, dpi.PixelsPerInchY, PixelFormats.Pbgra32);
                picture.Render(drawing);
                var png = new PngBitmapEncoder();
                png.Frames.Add(BitmapFrame.Create(picture));
                using (FileStream output = File.Create(file))
                {
                    png.Save(output);
                }
                return (window as Window)?.Title ?? window.GetType().Name;
            }
            catch (Exception e)
            {
                return e.GetType().Name + ": " + e.Message;
            }
        }
    }
}
