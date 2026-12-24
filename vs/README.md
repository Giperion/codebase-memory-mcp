# CodeBase for Visual Studio 2022 and 2026

A frontend for the server: find a symbol, a file or references in a C++ tree of any size, with the keys of another
widely used extension. All searching is done by `codebase-memory-mcp.exe`, which is inside the VSIX; the
protocol is [docs/EDITOR.md](../docs/EDITOR.md). C#, .NET Framework 4.7.2, one VSIX for both versions.

```bat
build.bat vsix
```

makes `build\vs\CodeBase.vsix` with the MSBuild of Visual Studio. Nothing is downloaded: the packages
`Microsoft.VisualStudio.SDK` 17.0.31902.203 and `Microsoft.VSSDK.BuildTools` 17.0.5233 have to be in
`%USERPROFILE%\.nuget\packages`. A double click on the VSIX installs it. If the menu "Расширения > CodeBase" is missing
after the next start, run `devenv /updateConfiguration` once.

## Keys

| Key | Where | Command | Hides in Visual Studio |
|---|---|---|---|
| Shift+Alt+S | everywhere | `CodeBase.FindSymbolDialog` | as the second key of Shift+Alt+L, Shift+Alt+S: `Edit.SortLines` |
| Shift+Alt+A | text editor | `CodeBase.FindSymbolDialog` | `Project.AddExistingItem` |
| Shift+Alt+O | everywhere | `CodeBase.OpenFileInSolutionDialog` | `File.OpenWebSite` |
| Shift+Alt+F | text editor | `CodeBase.FindReferences` | `Edit.GoToText` |
| Alt+G | text editor | `CodeBase.GotoImplementation` | `Edit.BriefBrowse`, only in the keyboard scheme "Visual C++ 6" |
| Shift+Alt+G | text editor | `CodeBase.GotoRelated` | nothing |
| Alt+M | text editor | `CodeBase.ListMethodsInCurrentFile` | nothing |
| Alt+O | text editor | `CodeBase.OpenCorrespondingFile` | nothing |
| Alt+Left | text editor | `CodeBase.NavigateBack` | `View.Backward`; still runs if there was no jump |
| F8, Shift+F8 (in the scheme "Visual C++ 6" also F4, Shift+F4) | everywhere | next and previous reference: `Edit.GoToNextLocation` and `Edit.GoToPrevLocation` of Visual Studio, which go through the last list of results | nothing |
| none | | `CodeBase.NavigateForward`, `ShowReferences`, `CopyAnswer`, `ReportAnswer`, `RebuildIndex`, `ShowLog`, `ShowOptions` | |

The hidden commands stay in the menus; outside of the text editor the keys marked "text editor" do what they always did. A
designer with a key of its own in its window (Shift+Alt+S in the image editor) keeps it.

Where the keys come from:

- The [documentation of the other extension](https://www.wholetomato.com/documentation/configuration/keyboard-shortcuts),
  read in December 2026, for all but one, with the scopes. Its tips of the day name Shift+Alt+O, Shift+Alt+S, Alt+G,
  Shift+Alt+G and Alt+M, too.
- Added: Shift+Alt+A for "find symbol" in the text editor, and Shift+Alt+O everywhere.
- Not taken, because the documentation says that they are only assigned when somebody accepts the "recommended" keys: Alt+Right (navigate forward), Alt+Up and Alt+Down (next and previous scope),
  Alt+K, Ctrl+Shift+V, Ctrl+0, Shift+Alt+[ and ].
- Free, because the function is not offered: Shift+Alt+H, Shift+Alt+Q, Shift+Alt+C, Shift+Alt+R, Alt+[, Alt+].

The keys are in two scopes of their own, "CodeBase: везде" and "CodeBase: текстовый редактор", and can be changed in the options
under "Клавиатура". `Keys.cs` says why: in the common scopes they would take the keys away from the other extension even while
this one stays away. The settings of the user are never written.

## The search windows

| In all of them | |
|---|---|
| Up, Down, PgUp, PgDn, Ctrl+Home, Ctrl+End | move in the list while the text field has the focus; Home and End, too, if it is empty |
| Shift with these, Shift+click, Ctrl+click | select several rows |
| Enter, double click | opens what is selected, at most 30 places |
| Ctrl+Enter | opens it and keeps the window |
| Alt+O | opens the header or source that belongs to the row |
| Ctrl+Z with nothing to undo | the texts of the times before |
| Ctrl+C with no text selected | copies the paths |
| `several words`, `-word` | all have to fit; is left out |
| `.word`, `word.` | the start, the end of a name. In file names a dot is a dot: `.world` is the start or `.world` itself |

A window starts with what is selected in the editor; "find symbol" without a selection with the name at the caret, which the other
extension does not do; else with its last text and row. The text is selected, so typing replaces it, and Ctrl+Z brings the last
one back. Size, place, widths of the columns and switches are remembered. Switches have keys with Alt; those that the other
extension has, too, are the same: Alt+S only the game project, Alt+C only types, Alt+F abbreviations, Alt+I start with the text
of the editor, Alt+L code (there: tooltips).

- **Find symbol**: also Alt+U functions, Alt+V variables, Alt+K macros, Alt+T no third-party code, Ctrl+F references.
- **Open file**: open files first, that used before this one at the top; header and source together; `folder/` for the path,
  `a, b` for one or the other, `world.cpp:15` and `world.cpp(15,40)` for a line, or a whole pasted path. Ctrl+A selects all
  rows.
- **Methods of the file**: drops down at the top of the editor, on the function around the caret; a click elsewhere closes it.
  In the order of the file or by name (Alt+N), with variables (Alt+V) and macros (Alt+K). Words may also stand in the scope or
  the parameters. Shows text that is not saved.
- **Corresponding file**: opens the only one at once, where the caret was if it is open already; several make a menu. A file
  that the index does not have is looked for in the same folder.

These keys and the syntax of the filters follow the documentation of the other extension for
[symbols](https://www.wholetomato.com/documentation/navigation/find-symbol-in-solution),
[files](https://www.wholetomato.com/documentation/navigation/open-file-in-solution),
[methods](https://www.wholetomato.com/documentation/navigation/list-methods-in-file) and the
[corresponding file](https://www.wholetomato.com/documentation/navigation/open-corresponding-file), read in December 2026;
Alt+U, Alt+V, Alt+K, Alt+T, Alt+N, Alt+O in a list, Ctrl+Enter and Ctrl+C are our own. Not taken over: matching the case (Alt+M),
the permanent filter for files, and the choice of the sources of files.

## References and "Goto"

Shift+Alt+F opens the window "Ссылки CodeBase": module, file, line, with the name on blue ground where it is read and on red
where it is written, the function around it, and a mark if the place is not certain. Places that the server could not resolve
are in a part of their own with the reason. The game comes first. Large answers come in pages; after 40,000 places the window
asks before it loads more. The last 12 results stay in the list at the top.

If it is not certain what the name at the caret means, a menu asks, and the server's own guess is the first line in it.

Keys in the list, from the [documentation of the other extension](https://www.wholetomato.com/documentation/navigation/find-references):
D declarations, R read, W written, O through a base class, G guessed and unknown, P only the game, L line numbers and functions,
F5 repeats, F3 and Shift+F3 next and previous (there they search in the results), Ctrl+F the filter, Del removes a line, Ctrl+Break
stops. Its I, M, S and H have no counterpart. Our own: Ctrl+Left and Ctrl+Right close and open all groups.

Alt+G leads to the definition, from there to the declaration. If the server is not sure which one of several symbols is meant, it
does not jump but shows them in a menu, its own guess first. Shift+Alt+G shows a menu: definition and declarations, type of the
variable or result, base classes, derived classes, base function, overrides, callers, called functions, who writes, who creates,
the corresponding file. What takes longer fills in while the menu is open.

To judge the server: at the lower right the window says what an agent would have got for the same name, a click shows that answer,
the button beside it copies it. "Сообщить об ошибке ответа" writes question, answer, versions and the lines around the place to
`reports` in the folder of the index and opens the file.

## If the other extension is enabled

Then this one only writes "Visual Assist включен, ..." to the pane "CodeBase" of the Output window and to `ActivityLog.xml` (which
Visual Studio only writes when started with `/log`). No command is visible, no key taken, no server started. Enabled means:
its package is registered, that is, it is not switched off under "Управление расширениями". Its own on/off switch does not count,
because its commands keep the keys. Visual Studio only enables extensions with a restart; before each command it is checked again
all the same.

## How it works

- `CodeBasePackage` loads in the background, asks `OtherAssistant`, then makes the parts below and sets the UI context that
  shows the commands.
- `Core/Workspace`: the open solution. Finds the root (the folder of the engine if the solution is inside of one, else that of
  the solution) and the `.uproject`, opens the index or has it built, with the time in the status bar, a line in the log and
  a bar at the top when a folder is indexed for the first time. Closing the solution ends the server. `AskAsync()` is the way to
  ask from a command; the exceptions have texts for the user.
- `Core/Server` starts `ServerProcess` with the first question and again after a crash, at most four times in two minutes. No
  answer within 90 seconds counts as a crash. A job object ends the server even if Visual Studio crashes.
- `Core/Navigator` opens a place and remembers the jumps; `Core/EditorContext` is the caret as the server wants it, with the
  text if the file is not saved.
- `Search/SearchWindow` is the base of the search windows: override `FindAsync()`, which runs in the background and is cancelled
  by the next letter. It asks for the best 100 rows, and for up to 1000 when the typing pauses. `SearchRowView` draws a whole
  row by itself, because the list is made anew with every key; `SearchQuery` finds the letters that fit, and filters the list
  of methods, which is known in full. `Ui/Styles.xaml` has the styles with the colours of the theme, `Ui/Icons` the pictures of
  Visual Studio. With `CBM_TRACE=1` in the environment the log says how long each list took.
- `References/`: `ReferencesQuestion` can be asked again after an edit, `ReferencesSearch` loads the pages, `ReferencesTree` makes
  the rows in the background, `ReferencesControl` shows them. `ReferencesCommands.FindAsync()` is the way in for others.
- `Goto/GotoMenu` is the menu at the caret. The editor keeps the focus, as with IntelliSense; the class says why.
- `Core/OpenText` finds a line again that has moved in an open file; `Core/ServerText` has the Russian texts for what the server
  says in English; `Core/LastAnswer` is what the report is made of.
- Options: "Средства > Параметры > CodeBase". The index is in `<drive of the sources>:\CodeBaseCache` by default. Root, `.uproject`
  and third-party code are remembered for each solution.

Nothing may wait on the UI thread. What goes wrong is told in the status bar and in the log, never by a message box.

## Tests

`build.bat vsix tests` also builds `build\vs\bin\Drive\drive.exe` and two extensions for it. It drives a Visual Studio with the root
suffix `CbmExp` on a desktop of its own, so nobody sees it or loses the focus, and never touches the normal instance:

```bat
set CBM_TEST_DIR=C:\test
drive 2022 prepare
drive 2022 install build\vs\CodeBase.vsix
drive 2022 install build\vs\test-Eyes.vsix
drive 2022 start C:\test\Small.sln
drive 2022 set CodeBase General CacheFolder C:\test\cache
drive 2022 open C:\test\main.cpp 6 10
drive 2022 keys Alt+G
drive 2022 where
drive 2022 keys Shift+Alt+S
drive 2022 text gtwrld
drive 2022 shot C:\test\find.png
drive 2022 blocks
drive 2022 quit
```

`drive` alone lists all steps. One instance at a time, and `quit` at the end. The very first start of 2022 stops at an advertisement:
`drive 2022 invoke "Не сейчас"`, then `start` again after `quit`. `install` unpacks the VSIX itself, because `VSIXInstaller.exe` also has
the normal instance build its caches anew, even with `/rootSuffix`. While a dialog is open only `keys`, `text`, `shot`, `tree`,
`invoke` and `windows` answer.

With `CBM_TEST_SUFFIX` set to another suffix two people can test at the same time. Letters go to whatever has the focus: with a file of the
engine open, press none.

- `Eyes` makes the pictures from the inside, because WPF does not draw on a desktop that is not shown. It also notes when the main
  thread was busy (`drive 2022 blocks`). About 200 ms of each window that opens are WPF waiting for its own graphics thread
  (`MilComposition_SyncFlush`), perhaps only because that desktop is not shown.
- `StandIn` has the number of the other extension and some of its keys, for the test that this one stays away.
