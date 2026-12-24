using System;
using System.IO;
using System.Threading;
using System.Threading.Tasks;
using Newtonsoft.Json.Linq;

namespace CodeBase
{
    /// <summary>
    /// The server of this Visual Studio: started at the first question, started again after a crash, ended with Visual
    /// Studio. See docs/EDITOR.md for the methods.
    /// </summary>
    internal sealed class Server : IDisposable
    {
        /// <summary>So many crashes within CrashTime, and the server stays down until the settings or the solution
        /// change: a server that crashes at every start must not be started for ever.</summary>
        private const int MostCrashes = 4;
        private static readonly TimeSpan CrashTime = TimeSpan.FromMinutes(2);

        /// <summary>The server itself gives up after a minute.</summary>
        private static readonly TimeSpan LongestAnswer = TimeSpan.FromSeconds(90);
        private static readonly TimeSpan LongestStart = TimeSpan.FromSeconds(20);

        private readonly SemaphoreSlim starting = new SemaphoreSlim(1);
        private readonly object gate = new object();
        private readonly DateTime[] crashes = new DateTime[MostCrashes];
        private ServerProcess process;
        private string exe, cacheFolder;
        private JObject opened; // the parameters of editor/open for a new process
        private bool disposed;

        /// <summary>The process ended by itself. Not on the UI thread.</summary>
        public event Action Crashed;

        public int ProcessId => process?.Id ?? 0;

        /// <summary>The program, and what it says about its version; null as long as none was started.</summary>
        public string Exe => exe;
        public string Version { get; private set; }

        /// <summary>Takes effect with the next question. An old process with other settings ends.</summary>
        public void Configure(string serverExe, string folder)
        {
            lock (gate)
            {
                Array.Clear(crashes, 0, crashes.Length);
                if (exe == serverExe && cacheFolder == folder)
                {
                    return;
                }
                exe = serverExe;
                cacheFolder = folder;
                opened = null;
                Stop();
            }
        }

        /// <summary>Tells the server which project is meant from now on; a new process after a crash is told, too.</summary>
        public async Task<JObject> OpenAsync(JObject parameters, CancellationToken cancel)
        {
            lock (gate)
            {
                opened = null;
            }
            var state = (JObject)await CallAsync("editor/open", parameters, cancel).ConfigureAwait(false);
            lock (gate)
            {
                opened = parameters;
            }
            return state;
        }

        /// <summary>
        /// Asks the server; any thread. OperationCanceledException if `cancel` says so, ServerErrorException for an answer
        /// that is an error, ServerGoneException if there is no server.
        /// </summary>
        public async Task<JToken> CallAsync(string method, object parameters, CancellationToken cancel)
        {
            ServerProcess server = await GetProcessAsync(cancel).ConfigureAwait(false);
            using (var limited = CancellationTokenSource.CreateLinkedTokenSource(cancel))
            {
                limited.CancelAfter(LongestAnswer);
                try
                {
                    return await server.CallAsync(method, parameters, limited.Token).ConfigureAwait(false);
                }
                catch (OperationCanceledException) when (!cancel.IsCancellationRequested)
                {
                    Log.Write($"Сервер не ответил на {method} за {LongestAnswer.TotalSeconds} с, запускаю заново");
                    lock (gate)
                    {
                        if (process == server)
                        {
                            Stop();
                        }
                    }
                    throw new ServerGoneException("Сервер не ответил вовремя");
                }
            }
        }

        public void Dispose()
        {
            lock (gate)
            {
                disposed = true;
                Stop();
            }
        }

        private void Stop()
        {
            process?.Dispose();
            process = null;
        }

        private async Task<ServerProcess> GetProcessAsync(CancellationToken cancel)
        {
            ServerProcess ready = process;
            if (ready != null && !ready.HasEnded)
            {
                return ready;
            }
            await starting.WaitAsync(cancel).ConfigureAwait(false);
            try
            {
                return await Task.Run(StartAsync, cancel).ConfigureAwait(false);
            }
            finally
            {
                starting.Release();
            }
        }

        private async Task<ServerProcess> StartAsync()
        {
            ServerProcess started;
            JObject open;
            lock (gate)
            {
                if (process != null && !process.HasEnded)
                {
                    return process;
                }
                if (disposed || exe == null)
                {
                    throw new ServerGoneException("Сервер не настроен: откройте решение");
                }
                if (DateTime.UtcNow - crashes[0] < CrashTime)
                {
                    throw new ServerGoneException("Сервер упал несколько раз подряд и больше не запускается, см. журнал «CodeBase». "
                                                  + "Перестройте индекс или откройте решение заново.");
                }
                if (!File.Exists(exe))
                {
                    throw new ServerGoneException("Нет файла сервера: " + exe);
                }
                try
                {
                    started = new ServerProcess(exe, cacheFolder);
                }
                catch (Exception e)
                {
                    throw new ServerGoneException("Сервер не запустился: " + e.Message, e);
                }
                started.Gone += OnGone;
                process = started;
                open = opened;
            }
            Log.Write($"Сервер запущен: {exe}, процесс {started.Id}, индекс в {cacheFolder}");
            try
            {
                using (var limit = new CancellationTokenSource(LongestStart))
                {
                    await GreetAsync(started, open, limit.Token).ConfigureAwait(false);
                }
                return started;
            }
            catch (OperationCanceledException)
            {
                lock (gate)
                {
                    if (process == started)
                    {
                        Stop();
                    }
                }
                throw new ServerGoneException("Сервер запущен, но не отвечает: " + exe);
            }
        }

        private async Task GreetAsync(ServerProcess server, JObject open, CancellationToken cancel)
        {
            var hello = new
            {
                protocolVersion = "2024-11-05",
                capabilities = new object(),
                clientInfo = new { name = "Visual Studio", version = "1" }
            };
            JToken welcome = await server.CallAsync("initialize", hello, cancel).ConfigureAwait(false);
            Version = (string)welcome?["serverInfo"]?["version"];
            server.Notify("notifications/initialized", new object());
            if (open != null)
            {
                await server.CallAsync("editor/open", open, cancel).ConfigureAwait(false);
            }
        }

        private void OnGone(ServerProcess gone)
        {
            lock (gate)
            {
                Array.Copy(crashes, 1, crashes, 0, crashes.Length - 1);
                crashes[crashes.Length - 1] = DateTime.UtcNow;
                if (process == gone)
                {
                    process = null;
                }
            }
            Crashed?.Invoke();
        }
    }
}
