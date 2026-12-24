using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.Drawing;
using System.Drawing.Imaging;
using System.IO;
using System.IO.Compression;
using System.IO.Pipes;
using System.Linq;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.ComTypes;
using System.Text;
using System.Threading;
using System.Windows.Automation;
using System.Xml.Linq;

namespace CodeBase.Tests
{
    /// <summary>
    /// Drives a Visual Studio with the root suffix CbmExp on a desktop of its own, so that nobody who works at the
    /// computer sees anything of it. Every call is one step; the process is remembered in %CBM_TEST_DIR%. See vs/README.md.
    /// </summary>
    internal static class Program
    {
        /// <summary>With another suffix, set in %CBM_TEST_SUFFIX%, two people can test at the same time.</summary>
        private static readonly string Suffix = Environment.GetEnvironmentVariable("CBM_TEST_SUFFIX") ?? "CbmExp";
        private static readonly string DesktopName = "CbmTests" + (Suffix == "CbmExp" ? "" : Suffix);
        private const string Usage = @"drive <2022|2026> <step>
  prepare                  makes the instance CbmExp
  install <vsix>           unpacks an extension there; not while it runs
  uninstall <name>         that of the file, without .vsix
  start [solution or file]
  exec <command> [args]    runs a command; does not wait for a dialog that it opens
  keys <Shift+Alt+S> ...   presses keys in the window that has the focus
  text <text>              types text
  open <file> <line> <column>
  where                    file, line and column of the caret
  shot <png> [part of the title, or * for a page of the options]
  windows                  the visible windows
  invoke <name> [title]    presses the button or link with this name
  tree [title]             what automation sees in a window
  click <x> <y> [title]    clicks into a window, in pixels of its picture; not in WPF
  move <left> <top> <width> <height> [title]
  close [title]            closes a window as its cross does
  float <title> <width> <height>  undocks a tool window
  theme [part of the name] sets the theme of colours; says their names
  blocks                   when the main thread was busy for 30 ms or more since the last call, and how long
  log [text] [seconds]     the pane ""CodeBase""; waits until it has the text
  bindings [part]          all key bindings, as command<tab>key<tab>number
  properties <category> <page>
  get <category> <page> <property> / set ... <value>
  quit                     closes this instance, saves nothing; ends the process after 40 seconds
  delete                   removes the instance CbmExp from the disk";

        private static IntPtr desktop;
        private static string home, version, install, stateFile;

        [STAThread]
        private static int Main(string[] args)
        {
            Console.OutputEncoding = new UTF8Encoding(false);
            if (args.Length < 2 || !TryFindVisualStudio(args[0]))
            {
                Console.Error.WriteLine(Usage);
                return 2;
            }
            home = Environment.GetEnvironmentVariable("CBM_TEST_DIR") ?? Path.GetTempPath();
            stateFile = Path.Combine(home, $"drive-{args[0]}.txt");
            Native.SetProcessDpiAwarenessContext(new IntPtr(-4)); // pictures in real pixels
            desktop = Native.CreateDesktop(DesktopName, IntPtr.Zero, IntPtr.Zero, 0, Native.AllAccess, IntPtr.Zero);
            if (desktop == IntPtr.Zero)
            {
                throw new Win32Exception();
            }
            if (Environment.GetEnvironmentVariable("CBM_ON_DESKTOP") != DesktopName)
            {
                return RunOnDesktop();
            }
            try
            {
                Run(args[1], args.Skip(2).ToArray());
                return 0;
            }
            catch (Exception e)
            {
                Console.Error.WriteLine(e is ApplicationException ? e.Message : e.ToString());
                return 1;
            }
        }

        /// <summary>The same step in a process on the other desktop: windows, automation and the table of running COM
        /// objects are only seen from there.</summary>
        private static int RunOnDesktop()
        {
            Environment.SetEnvironmentVariable("CBM_ON_DESKTOP", DesktopName);
            using (Process process = Launch(Environment.CommandLine, visibleOutput: true))
            {
                process.WaitForExit();
                return process.ExitCode;
            }
        }

        private static void Run(string step, string[] a)
        {
            switch (step)
            {
            case "prepare": Prepare(); break;
            case "install": Install(Path.GetFullPath(a[0])); break;
            case "uninstall": Uninstall(a[0]); Prepare(); break;
            case "start": Start(a.Length > 0 ? Path.GetFullPath(a[0]) : null); break;
            case "exec": Exec(a[0], string.Join(" ", a.Skip(1))); break;
            case "keys": Keys(a); break;
            case "text": Type(string.Join(" ", a)); break;
            case "open": Open(a[0], int.Parse(a[1]), int.Parse(a[2])); break;
            case "where": Where(); break;
            case "shot": Shot(a[0], a.Length > 1 ? a[1] : null); break;
            case "windows": ListWindows(); break;
            case "invoke": Invoke(a[0], a.Length > 1 ? a[1] : null); break;
            case "tree": ShowTree(AutomationElement.FromHandle(Window(a.Length > 0 ? a[0] : null)), ""); break;
            case "click": Click(int.Parse(a[0]), int.Parse(a[1]), a.Length > 2 ? a[2] : null); break;
            case "move": Native.SetWindowPos(Window(a.Length > 4 ? a[4] : null), IntPtr.Zero, int.Parse(a[0]), int.Parse(a[1]), int.Parse(a[2]), int.Parse(a[3]), 0x14); break;
            case "close": Native.PostMessage(Window(a.Length > 0 ? a[0] : null), Native.WmClose, IntPtr.Zero, IntPtr.Zero); break;
            case "log": ShowLog(a.Length > 0 ? a[0] : null, a.Length > 1 ? int.Parse(a[1]) : 30); break;
            case "bindings": Bindings(a.Length > 0 ? a[0] : ""); break;
            case "get": Console.WriteLine((object)Dte().Properties[a[0], a[1]].Item(a[2]).Value); break;
            case "properties": Properties(a[0], a[1]); break;
            case "set": Set(Dte().Properties[a[0], a[1]].Item(a[2]), a[3]); break;
            case "quit": Quit(); break;
            case "float": Float(Dte().Windows.Item(a[0]), int.Parse(a[1]), int.Parse(a[2])); break;
            case "theme": Console.WriteLine(AskEyes(Running().Id, "theme|" + (a.Length > 0 ? a[0] : ""))); break;
            case "blocks": Console.WriteLine(AskEyes(Running().Id, "blocks|")); break;
            case "delete": Delete(); break;
            default: throw new ApplicationException(Usage);
            }
        }

        // ---- the installation ----

        private static bool TryFindVisualStudio(string year)
        {
            version = year == "2022" ? "17.0" : year == "2026" ? "18.0" : null;
            if (version == null)
            {
                return false;
            }
            string where = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFilesX86),
                                        @"Microsoft Visual Studio\Installer\vswhere.exe");
            string range = year == "2022" ? "[17.0,18.0)" : "[18.0,19.0)";
            install = Capture(where, $"-version {range} -products * -latest -property installationPath").Trim();
            return install != "";
        }

        /// <summary>The folder of the owner's own instance. Only its name is used.</summary>
        private static string NormalFolder()
        {
            string where = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFilesX86),
                                        @"Microsoft Visual Studio\Installer\vswhere.exe");
            string id = Capture(where, $"-path \"{install}\" -property instanceId").Trim();
            return Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
                                @"Microsoft\VisualStudio", version + "_" + id);
        }

        private static string DevEnv => Path.Combine(install, @"Common7\IDE\devenv.exe");

        /// <summary>Makes the hive, and brings it up to date after an extension has come or gone: Visual Studio does not see
        /// that by itself in an instance with a suffix.</summary>
        private static void Prepare()
        {
            using (Process process = Launch(Quote(DevEnv) + " /rootSuffix " + Suffix + " /updateConfiguration /log " + Quote(Path.Combine(home, "configuration-" + version + ".xml"))))
            {
                while (!process.WaitForExit(1000))
                {
                    DismissShortcuts();
                }
            }
        }

        /// <summary>
        /// Unpacks the extension into the instance. Not with VSIXInstaller.exe: whatever suffix it is given, at the end it
        /// has the normal instance of the owner build its configuration anew, too.
        /// </summary>
        private static void Install(string vsix)
        {
            string folder = ExtensionFolder(Path.GetFileNameWithoutExtension(vsix));
            Uninstall(Path.GetFileNameWithoutExtension(vsix));
            ZipFile.ExtractToDirectory(vsix, folder);
            foreach (string extra in new[] { "[Content_Types].xml", "manifest.json", "catalog.json" })
            {
                File.Delete(Path.Combine(folder, extra)); // those of the package, not of the extension
            }
            Enable(folder);
            Prepare();
            Console.WriteLine("unpacked to " + folder);
        }

        /// <summary>What lies in the folder of the user only loads if it stands in this list.</summary>
        private static void Enable(string folder)
        {
            XElement identity = XDocument.Load(Path.Combine(folder, "extension.vsixmanifest")).Descendants()
                .First(e => e.Name.LocalName == "Identity");
            string id = identity.Attribute("Id").Value + "," + identity.Attribute("Version").Value;
            // The path has to end with a backslash; doubled, because a quotation mark follows.
            Capture(Path.Combine(install, @"Common7\IDE\VsRegEdit.exe"),
                    $"set \"{install}\" {Suffix} HKCU ExtensionManager\\EnabledExtensions \"{id}\" string \"{folder}\\\\\"");
        }

        private static void Uninstall(string name)
        {
            string folder = ExtensionFolder(name);
            if (Directory.Exists(folder))
            {
                Directory.Delete(folder, true);
            }
        }

        private static string ExtensionFolder(string name) => Path.Combine(NormalFolder() + Suffix, "Extensions", "CbmTests", name);

        /// <summary>Broken links (.lnk) in the folder of an extension: Windows asks about each,
        /// if a program reads the list of extensions. "No" and "Cancel" leave them as they are.</summary>
        private static void DismissShortcuts()
        {
            foreach (IntPtr window in Windows().Where(w => ClassName(w) == "#32770" && Title(w).IndexOf("ярлык", StringComparison.Ordinal) >= 0))
            {
                foreach (int answer in new[] { 7, 2 }) // IDNO, IDCANCEL
                {
                    IntPtr button = Native.GetDlgItem(window, answer);
                    if (button != IntPtr.Zero)
                    {
                        Native.PostMessage(button, Native.ButtonClick, IntPtr.Zero, IntPtr.Zero);
                        break;
                    }
                }
            }
        }

        private static void Delete()
        {
            foreach (string root in new[] { Environment.SpecialFolder.LocalApplicationData, Environment.SpecialFolder.ApplicationData }
                         .Select(Environment.GetFolderPath))
            {
                string folder = Path.Combine(root, @"Microsoft\VisualStudio", Path.GetFileName(NormalFolder()) + Suffix);
                if (Directory.Exists(folder))
                {
                    Directory.Delete(folder, true);
                    Console.WriteLine("deleted " + folder);
                }
            }
        }

        // ---- the process ----

        private static void Start(string file)
        {
            if (FindProcess() != null)
            {
                throw new ApplicationException("it runs already");
            }
            int id;
            using (Process process = Launch(Quote(DevEnv) + " /rootSuffix " + Suffix + " /noSplash /log " + Quote(Path.Combine(home, "activity-" + version + ".xml")) + (file != null ? " " + Quote(file) : "")))
            {
                id = process.Id;
                File.WriteAllText(stateFile, id + " " + process.StartTime.Ticks);
            }
            Console.WriteLine("process " + id);
            var clock = Stopwatch.StartNew();
            while (clock.Elapsed.TotalSeconds < 180)
            {
                Thread.Sleep(500);
                DismissShortcuts();
                if (FindProcess() == null)
                {
                    throw new ApplicationException("devenv ended");
                }
                if (FindDte(id) != null)
                {
                    dynamic dte = Dte();
                    dte.UserControl = true;
                    TurnSyncOff(dte);
                    Console.WriteLine($"ready after {clock.Elapsed.TotalSeconds:0} s: {dte.Name} {dte.Version}");
                    return;
                }
            }
            throw new ApplicationException("no DTE after 180 s; see: windows, shot");
        }

        /// <summary>Settings must not get from this instance to the others of the same account.</summary>
        private static void TurnSyncOff(dynamic dte)
        {
            dynamic enabled = dte.Properties["Environment", "RoamingSettings"].Item("RoamingEnabled");
            if ((bool)enabled.Value)
            {
                enabled.Value = false;
                Console.WriteLine("sync of settings was on, now it is off");
            }
        }

        private static Process Launch(string commandLine, bool visibleOutput = false)
        {
            var startup = new Native.StartupInfo { Desktop = @"WinSta0\" + DesktopName };
            startup.Size = Marshal.SizeOf(startup);
            if (visibleOutput)
            {
                startup.Flags = 0x100; // STARTF_USESTDHANDLES
                startup.Input = Native.GetStdHandle(-10);
                startup.Output = Native.GetStdHandle(-11);
                startup.Error = Native.GetStdHandle(-12);
            }
            if (!Native.CreateProcess(null, new StringBuilder(commandLine), IntPtr.Zero, IntPtr.Zero, visibleOutput, 0, IntPtr.Zero, null, ref startup,
                                      out Native.ProcessInformation information))
            {
                throw new Win32Exception();
            }
            Native.CloseHandle(information.Thread);
            Process process = Process.GetProcessById(information.ProcessId);
            _ = process.Handle; // opened while it is sure that it is there: for the exit code
            Native.CloseHandle(information.Process);
            return process;
        }

        /// <summary>Only ever the process that start() made: the number and the time have to fit.</summary>
        private static Process FindProcess()
        {
            if (!File.Exists(stateFile))
            {
                return null;
            }
            string[] state = File.ReadAllText(stateFile).Split(' ');
            try
            {
                Process process = Process.GetProcessById(int.Parse(state[0]));
                return process.StartTime.Ticks == long.Parse(state[1]) && !process.HasExited ? process : null;
            }
            catch (ArgumentException)
            {
                return null;
            }
        }

        private static Process Running() => FindProcess() ?? throw new ApplicationException("it does not run");

        private static object FindDte(int process)
        {
            Marshal.ThrowExceptionForHR(Native.GetRunningObjectTable(0, out IRunningObjectTable table));
            Marshal.ThrowExceptionForHR(Native.CreateBindCtx(0, out IBindCtx context));
            table.EnumRunning(out IEnumMoniker all);
            var one = new IMoniker[1];
            while (all.Next(1, one, IntPtr.Zero) == 0)
            {
                one[0].GetDisplayName(context, null, out string name);
                if (name == $"!VisualStudio.DTE.{version}:{process}")
                {
                    Marshal.ThrowExceptionForHR(table.GetObject(one[0], out object found));
                    return found;
                }
            }
            return null;
        }

        private static dynamic Dte()
        {
            Native.CoRegisterMessageFilter(new RetryFilter(), out _);
            return FindDte(Running().Id) ?? throw new ApplicationException("no DTE yet");
        }

        private static void Quit()
        {
            Process process = Running();
            var call = new Thread(() =>
            {
                try
                {
                    dynamic dte = Dte();
                    dte.Documents.CloseAll(2); // vsSaveChangesNo: no question
                    dte.Quit();
                }
                catch (Exception e)
                {
                    Console.WriteLine("Quit: " + e.Message);
                }
            }) { IsBackground = true };
            call.SetApartmentState(ApartmentState.STA);
            call.Start();
            if (!process.WaitForExit(40000))
            {
                Console.WriteLine("killed");
                process.Kill();
            }
            else
            {
                Console.WriteLine("closed");
            }
            File.Delete(stateFile);
        }

        // ---- steps ----

        private static void Exec(string command, string arguments)
        {
            Exception failure = null;
            var call = new Thread(() =>
            {
                try
                {
                    Dte().ExecuteCommand(command, arguments);
                }
                catch (Exception e)
                {
                    failure = e;
                }
            }) { IsBackground = true };
            call.SetApartmentState(ApartmentState.STA);
            call.Start();
            if (!call.Join(4000))
            {
                Console.WriteLine("still runs: a dialog?");
            }
            else if (failure != null)
            {
                throw new ApplicationException(command + ": " + failure.Message);
            }
        }

        private static void Open(string file, int line, int column)
        {
            dynamic dte = Dte();
            dynamic window = dte.ItemOperations.OpenFile(file);
            window.Activate();
            dte.ActiveDocument.Selection.MoveToLineAndOffset(line, column);
        }

        private static void Float(dynamic window, int width, int height)
        {
            window.IsFloating = true;
            window.Width = width;
            window.Height = height;
        }

        private static void Where()
        {
            dynamic dte = Dte();
            dynamic document = dte.ActiveDocument;
            Console.WriteLine(document == null ? "no document"
                                  : $"{document.FullName}:{document.Selection.ActivePoint.Line}:{document.Selection.ActivePoint.LineCharOffset}");
        }

        private static void ShowLog(string wanted, int seconds)
        {
            var clock = Stopwatch.StartNew();
            string text = "";
            do
            {
                try
                {
                    dynamic pane = Dte().Windows.Item("{34E76E81-EE4A-11D0-AE2E-00A0C90FFFC3}").Object.OutputWindowPanes.Item("CodeBase");
                    dynamic document = pane.TextDocument;
                    text = document.StartPoint.CreateEditPoint().GetText(document.EndPoint);
                }
                catch (ArgumentException)
                {
                    text = ""; // no such pane yet
                }
                if (wanted == null || text.Contains(wanted))
                {
                    Console.Write(text);
                    return;
                }
                Thread.Sleep(300);
            } while (clock.Elapsed.TotalSeconds < seconds);
            Console.Write(text);
            throw new ApplicationException($"\"{wanted}\" is not in the log after {seconds} s");
        }

        private static void Set(dynamic property, string value)
        {
            object old = property.Value;
            property.Value = old is null ? value : Convert.ChangeType(value, old.GetType());
        }

        private static void Properties(string category, string page)
        {
            foreach (dynamic one in Dte().Properties[category, page])
            {
                Console.WriteLine((string)one.Name);
            }
        }

        private static void Bindings(string part)
        {
            // With the number: that is how an extension names a command.
            foreach (dynamic command in Dte().Commands)
            {
                string name = command.Name;
                foreach (object key in (object[])command.Bindings)
                {
                    string line = name + "\t" + key + "\t" + command.Guid + ":" + command.ID;
                    if (line.IndexOf(part, StringComparison.OrdinalIgnoreCase) >= 0)
                    {
                        Console.WriteLine(line);
                    }
                }
            }
        }

        // ---- windows ----

        /// <summary>All windows of the desktop: nobody else has any there.</summary>
        private static List<IntPtr> Windows()
        {
            var found = new List<IntPtr>();
            Native.EnumDesktopWindows(desktop, (window, p) =>
            {
                Native.GetWindowRect(window, out Native.Rect r);
                if (Native.IsWindowVisible(window) && r.Right - r.Left > 60 && r.Bottom - r.Top > 30)
                {
                    found.Add(window);
                }
                return true;
            }, IntPtr.Zero);
            return found; // the topmost first
        }

        private static string Title(IntPtr window)
        {
            var text = new StringBuilder(512);
            Native.GetWindowText(window, text, text.Capacity);
            return text.ToString();
        }

        private static string ClassName(IntPtr window)
        {
            var text = new StringBuilder(256);
            Native.GetClassName(window, text, text.Capacity);
            return text.ToString();
        }

        private static void ListWindows()
        {
            foreach (IntPtr window in Windows())
            {
                Native.GetWindowRect(window, out Native.Rect r);
                Console.WriteLine($"{window.ToInt64():x} {r.Right - r.Left}x{r.Bottom - r.Top} at {r.Left},{r.Top} {Title(window)}");
            }
        }

        private static IntPtr Window(string title)
        {
            IntPtr window = Windows().FirstOrDefault(w => title == null || Title(w).IndexOf(title, StringComparison.OrdinalIgnoreCase) >= 0);
            return window != IntPtr.Zero ? window : throw new ApplicationException("no such window");
        }

        private static void Invoke(string name, string title)
        {
            AutomationElement found = AutomationElement.FromHandle(Window(title))
                .FindFirst(TreeScope.Descendants, new PropertyCondition(AutomationElement.NameProperty, name))
                ?? throw new ApplicationException("nothing has this name");
            if (found.Current.ClassName == "Button" && found.Current.NativeWindowHandle != 0)
            {
                // An old button: automation would make real key presses, which do not work here.
                Native.PostMessage(new IntPtr(found.Current.NativeWindowHandle), Native.ButtonClick, IntPtr.Zero, IntPtr.Zero);
            }
            else if (found.TryGetCurrentPattern(InvokePattern.Pattern, out object invoke))
            {
                ((InvokePattern)invoke).Invoke();
            }
            else if (found.TryGetCurrentPattern(SelectionItemPattern.Pattern, out object select))
            {
                ((SelectionItemPattern)select).Select();
            }
            else if (found.TryGetCurrentPattern(TogglePattern.Pattern, out object toggle))
            {
                ((TogglePattern)toggle).Toggle();
            }
            else
            {
                throw new ApplicationException("it cannot be pressed");
            }
        }

        private static void ShowTree(AutomationElement element, string indent)
        {
            AutomationElement.AutomationElementInformation it = element.Current;
            Console.WriteLine($"{indent}{it.ControlType.ProgrammaticName.Substring(12)} \"{it.Name}\" {it.ClassName}");
            foreach (AutomationElement child in element.FindAll(TreeScope.Children, Condition.TrueCondition))
            {
                ShowTree(child, indent + "  ");
            }
        }

        private static void Click(int x, int y, string title)
        {
            IntPtr window = Window(title);
            Native.GetWindowRect(window, out Native.Rect r);
            var point = new Native.Point { X = r.Left + x, Y = r.Top + y };
            Native.ScreenToClient(window, ref point);
            for (IntPtr child; (child = Native.RealChildWindowFromPoint(window, point)) != IntPtr.Zero && child != window; window = child)
            {
                Native.MapWindowPoints(window, child, ref point, 1);
            }
            var at = new IntPtr((point.Y << 16) | (point.X & 0xffff));
            Native.PostMessage(window, Native.WmMouseMove, IntPtr.Zero, at);
            Native.PostMessage(window, Native.WmLeftDown, new IntPtr(1), at);
            Native.PostMessage(window, Native.WmLeftUp, IntPtr.Zero, at);
        }

        private static string AskEyes(int process, string question)
        {
            using (var pipe = new NamedPipeClientStream("CbmEyes" + process))
            {
                pipe.Connect(10000);
                new StreamWriter(pipe) { AutoFlush = true }.WriteLine(question);
                return new StreamReader(pipe).ReadLine();
            }
        }

        /// <summary>The extension Eyes draws the windows of Visual Studio. Others, message boxes above all, are copied.</summary>
        private static void Shot(string file, string title)
        {
            file = Path.GetFullPath(file);
            IntPtr window = Window(title == "*" ? null : title);
            Native.GetWindowThreadProcessId(window, out int owner);
            if (title == "*" || ClassName(window).StartsWith("HwndWrapper", StringComparison.Ordinal))
            {
                Console.WriteLine(AskEyes(owner, file + "|" + (title == "*" ? title : Title(window))) + " -> " + file);
                return;
            }
            Native.GetWindowRect(window, out Native.Rect r);
            using (var picture = new Bitmap(r.Right - r.Left, r.Bottom - r.Top, PixelFormat.Format32bppRgb))
            {
                using (Graphics graphics = Graphics.FromImage(picture))
                {
                    IntPtr context = graphics.GetHdc();
                    Native.PrintWindow(window, context, 0);
                    graphics.ReleaseHdc(context);
                }
                picture.Save(file, ImageFormat.Png);
            }
            Console.WriteLine(Title(window) + " -> " + file);
        }

        /// <summary>Runs with the input queue of the topmost window of Visual Studio joined to this thread: only so the
        /// state of Shift and Alt can be set on a desktop that nobody sees.</summary>
        private static void WithInput(Action<IntPtr> run)
        {
            IntPtr window = Windows().FirstOrDefault();
            if (window == IntPtr.Zero)
            {
                throw new ApplicationException("no window");
            }
            int thread = Native.GetWindowThreadProcessId(window, out _);
            int here = Native.GetCurrentThreadId();
            if (!Native.AttachThreadInput(here, thread, true))
            {
                throw new Win32Exception();
            }
            try
            {
                IntPtr focus = Native.GetFocus();
                if (focus == IntPtr.Zero)
                {
                    Native.SetActiveWindow(window);
                    focus = Native.GetFocus();
                }
                run(focus != IntPtr.Zero ? focus : window);
            }
            finally
            {
                Native.AttachThreadInput(here, thread, false);
            }
        }

        private static void Keys(string[] all)
        {
            foreach (string keys in all)
            {
                WithInput(focus => Press(focus, keys));
                Thread.Sleep(150);
            }
        }

        private static void Press(IntPtr window, string keys)
        {
            string[] parts = keys.Split('+');
            var down = new byte[256];
            bool alt = false, control = false;
            foreach (string part in parts.Take(parts.Length - 1))
            {
                switch (part)
                {
                case "Shift": down[0x10] = down[0xA0] = 0x80; break;
                case "Ctrl": down[0x11] = down[0xA2] = 0x80; control = true; break;
                case "Alt": down[0x12] = down[0xA4] = 0x80; alt = true; break;
                default: throw new ApplicationException("unknown key " + part);
                }
            }
            string name = parts[parts.Length - 1];
            int key = name.Length == 1 ? char.ToUpperInvariant(name[0]) : (int)(ConsoleKey)Enum.Parse(typeof(ConsoleKey), name);
            bool extended = key >= 0x21 && key <= 0x28;
            long scan = Native.MapVirtualKey((uint)key, 0);
            long l = 1 | (scan << 16) | (extended ? 1L << 24 : 0) | (alt ? 1L << 29 : 0);
            bool system = alt && !control;
            down[key] = 0x80;
            Native.SetKeyboardState(down);
            if (system)
            {
                Native.PostMessage(window, Native.WmSysKeyDown, new IntPtr(0x12), new IntPtr(0x20380001));
            }
            Native.PostMessage(window, system ? Native.WmSysKeyDown : Native.WmKeyDown, new IntPtr(key), new IntPtr(l));
            Thread.Sleep(120); // until it has been handled
            Native.SetKeyboardState(new byte[256]);
            Native.PostMessage(window, system ? Native.WmSysKeyUp : Native.WmKeyUp, new IntPtr(key), new IntPtr(l | (3L << 30)));
            if (system)
            {
                Native.PostMessage(window, Native.WmKeyUp, new IntPtr(0x12), new IntPtr(0xC0380001L));
            }
        }

        private static void Type(string text)
        {
            WithInput(focus =>
            {
                foreach (char c in text)
                {
                    Native.PostMessage(focus, Native.WmChar, new IntPtr(c), new IntPtr(1));
                }
            });
        }

        // ---- helpers ----

        private static string Quote(string text) => "\"" + text + "\"";

        private static string Capture(string exe, string arguments)
        {
            using (Process process = Process.Start(new ProcessStartInfo(exe, arguments)
            {
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardOutput = true,
            }))
            {
                string text = process.StandardOutput.ReadToEnd();
                process.WaitForExit();
                return text;
            }
        }
    }
}
