using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using Newtonsoft.Json;
using Newtonsoft.Json.Linq;

namespace CodeBase
{
    /// <summary>The server answered with an error.</summary>
    internal sealed class ServerErrorException : Exception
    {
        public const int NoProject = -32001;

        public ServerErrorException(int code, string message) : base(message)
        {
            Code = code;
        }

        public int Code { get; }
    }

    /// <summary>The server ended before it answered, or could not be started.</summary>
    internal sealed class ServerGoneException : Exception
    {
        public ServerGoneException(string message, Exception inner = null) : base(message, inner)
        {
        }
    }

    /// <summary>
    /// One process of the server and the talk with it: JSON-RPC, one message per line. Nothing here waits on the caller's
    /// thread: one thread writes, one reads, one empties stderr. When the process has gone the object is of no more use.
    /// </summary>
    internal sealed class ServerProcess : IDisposable
    {
        private readonly Process process;
        private readonly JobHandle job;
        private readonly ConcurrentDictionary<long, TaskCompletionSource<JToken>> open =
            new ConcurrentDictionary<long, TaskCompletionSource<JToken>>();
        private readonly BlockingCollection<string> toSend = new BlockingCollection<string>();
        private long lastId;
        private int ended;
        private volatile bool closing;

        public ServerProcess(string exe, string cacheFolder)
        {
            Directory.CreateDirectory(cacheFolder);
            var start = new ProcessStartInfo(exe)
            {
                WorkingDirectory = cacheFolder,
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardInput = true,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                StandardOutputEncoding = new UTF8Encoding(false),
                StandardErrorEncoding = new UTF8Encoding(false),
            };
            start.EnvironmentVariables["CBM_CACHE_DIR"] = cacheFolder;
            job = new JobHandle();
            process = Process.Start(start);
            // Should Visual Studio crash, Windows ends the server and its workers.
            job.Add(process);
            StartThread(Send, "CodeBase: write");
            StartThread(Receive, "CodeBase: read");
            StartThread(ReadLog, "CodeBase: log");
        }

        public int Id => process.Id;

        /// <summary>The process ended by itself. On a thread of its own.</summary>
        public event Action<ServerProcess> Gone;

        public bool HasEnded => Volatile.Read(ref ended) != 0;

        public async Task<JToken> CallAsync(string method, object parameters, CancellationToken cancel)
        {
            cancel.ThrowIfCancellationRequested();
            long id = Interlocked.Increment(ref lastId);
            var answer = new TaskCompletionSource<JToken>(TaskCreationOptions.RunContinuationsAsynchronously);
            open[id] = answer;
            Post(new { jsonrpc = "2.0", id, method, @params = parameters ?? new object() });
            if (HasEnded)
            {
                EndOpen();
            }
            // A cancelled request gets no answer, so it ends here.
            using (cancel.Register(() =>
            {
                if (open.TryRemove(id, out _) && answer.TrySetCanceled(cancel))
                {
                    Notify("notifications/cancelled", new { requestId = id });
                }
            }))
            {
                return await answer.Task.ConfigureAwait(false);
            }
        }

        public void Notify(string method, object parameters)
        {
            Post(new { jsonrpc = "2.0", method, @params = parameters });
        }

        /// <summary>Ends the server without waiting for it: it does so when its input closes.</summary>
        public void Dispose()
        {
            closing = true;
            try
            {
                toSend.CompleteAdding();
            }
            catch (ObjectDisposedException)
            {
            }
            _ = Task.Run(() =>
            {
                try
                {
                    if (!process.WaitForExit(6000))
                    {
                        process.Kill();
                    }
                }
                catch (Exception e) when (e is InvalidOperationException || e is Win32Exception)
                {
                    // It has just ended.
                }
                job.Dispose();
            });
        }

        private static void StartThread(ThreadStart run, string name)
        {
            new Thread(run) { IsBackground = true, Name = name }.Start();
        }

        private void Post(object message)
        {
            string text = JsonConvert.SerializeObject(message, Formatting.None);
            try
            {
                toSend.Add(text);
            }
            catch (InvalidOperationException)
            {
                // Closed: whoever waits for an answer is told by End().
            }
        }

        private void Send()
        {
            try
            {
                using (Stream input = process.StandardInput.BaseStream)
                {
                    foreach (string text in toSend.GetConsumingEnumerable())
                    {
                        byte[] bytes = Encoding.UTF8.GetBytes(text + "\n");
                        input.Write(bytes, 0, bytes.Length);
                        input.Flush();
                    }
                }
            }
            catch (IOException)
            {
                // The process has gone; Receive() sees that, too.
            }
        }

        private void Receive()
        {
            try
            {
                string line;
                while ((line = process.StandardOutput.ReadLine()) != null)
                {
                    Take(line);
                }
            }
            catch (IOException)
            {
            }
            End();
        }

        private void Take(string line)
        {
            JObject message;
            try
            {
                using (var reader = new JsonTextReader(new StringReader(line)) { DateParseHandling = DateParseHandling.None })
                {
                    message = JObject.Load(reader);
                }
            }
            catch (JsonException e)
            {
                Log.Write("Непонятный ответ сервера: " + e.Message);
                return;
            }
            JToken id = message["id"];
            if (id == null || id.Type != JTokenType.Integer || !open.TryRemove((long)id, out var answer))
            {
                return; // somebody cancelled it
            }
            if (message["error"] is JObject error)
            {
                answer.TrySetException(new ServerErrorException((int?)error["code"] ?? 0, (string)error["message"] ?? "?"));
            }
            else
            {
                answer.TrySetResult(message["result"]);
            }
        }

        private void ReadLog()
        {
            try
            {
                string line;
                while ((line = process.StandardError.ReadLine()) != null)
                {
                    Log.Write("[server] " + line);
                }
            }
            catch (IOException)
            {
            }
        }

        private void End()
        {
            if (Interlocked.Exchange(ref ended, 1) != 0)
            {
                return;
            }
            string code = "?";
            try
            {
                if (process.WaitForExit(2000))
                {
                    code = "0x" + process.ExitCode.ToString("X");
                }
            }
            catch (InvalidOperationException)
            {
            }
            EndOpen();
            if (!closing)
            {
                Log.Write($"Сервер (процесс {process.Id}) завершился сам, код {code}");
                toSend.CompleteAdding();
                Gone?.Invoke(this);
                job.Dispose();
            }
        }

        private void EndOpen()
        {
            foreach (KeyValuePair<long, TaskCompletionSource<JToken>> one in open)
            {
                if (open.TryRemove(one.Key, out var answer))
                {
                    answer.TrySetException(new ServerGoneException("Сервер завершился, не ответив"));
                }
            }
        }

        /// <summary>A job object that ends its processes when the last handle to it closes.</summary>
        private sealed class JobHandle : IDisposable
        {
            private const uint KillOnJobClose = 0x2000;
            private const int ExtendedLimits = 9;
            private IntPtr handle;

            public JobHandle()
            {
                handle = CreateJobObject(IntPtr.Zero, null);
                var limits = new Limits { LimitFlags = KillOnJobClose };
                SetInformationJobObject(handle, ExtendedLimits, ref limits, Marshal.SizeOf<Limits>());
            }

            public void Add(Process process)
            {
                if (!AssignProcessToJobObject(handle, process.Handle))
                {
                    Log.Write("AssignProcessToJobObject: " + new Win32Exception().Message);
                }
            }

            public void Dispose()
            {
                IntPtr old = Interlocked.Exchange(ref handle, IntPtr.Zero);
                if (old != IntPtr.Zero)
                {
                    CloseHandle(old);
                }
            }

            /// <summary>JOBOBJECT_EXTENDED_LIMIT_INFORMATION.</summary>
            [StructLayout(LayoutKind.Sequential)]
            private struct Limits
            {
                public long PerProcessUserTimeLimit, PerJobUserTimeLimit;
                public uint LimitFlags;
                public UIntPtr MinimumWorkingSetSize, MaximumWorkingSetSize;
                public uint ActiveProcessLimit;
                public UIntPtr Affinity;
                public uint PriorityClass, SchedulingClass;
                public ulong ReadOperations, WriteOperations, OtherOperations, ReadBytes, WriteBytes, OtherBytes;
                public UIntPtr ProcessMemoryLimit, JobMemoryLimit, PeakProcessMemoryUsed, PeakJobMemoryUsed;
            }

            [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
            private static extern IntPtr CreateJobObject(IntPtr security, string name);

            [DllImport("kernel32.dll", SetLastError = true)]
            private static extern bool SetInformationJobObject(IntPtr job, int kind, ref Limits limits, int size);

            [DllImport("kernel32.dll", SetLastError = true)]
            private static extern bool AssignProcessToJobObject(IntPtr job, IntPtr process);

            [DllImport("kernel32.dll")]
            private static extern bool CloseHandle(IntPtr handle);
        }
    }
}
