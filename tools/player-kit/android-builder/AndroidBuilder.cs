// Windows desktop entry point. Uses the Windows .NET Framework: no Python,
// Android Studio, terminal, administrator account or SDK setup needed first.
// Tool installation is local; the SDK Manager's prompts go to the player, never answered automatically.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.IO.Compression;
using System.Net;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.Web.Script.Serialization;
using System.Windows.Forms;

internal static class Program
{
    [STAThread]
    static int Main(string[] args)
    {
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        if (args.Length == 2 && args[0] == "--job-test") return TestJob(args[1]);
        if (!Environment.Is64BitOperatingSystem) { MessageBox.Show("Android setup needs a 64-bit Windows PC (Intel or AMD). Use that PC to create the app for your Android phone.", "64-bit Windows required"); return 1; }
        using (var form = new Builder(args.Length == 2 && args[0] == "--bootstrap-test" ? args[1] :
                                      args.Length == 2 && args[0] == "--smoke-test" ? Path.Combine(Path.GetFullPath(args[1]), "state") : null))
        {
            if (args.Length == 2 && args[0] == "--bootstrap-test") return form.BootstrapTest();
            if (args.Length == 2 && args[0] == "--smoke-test") return form.SmokeTest(args[1]);
            bool created;
            using (var instance = new Mutex(true, "Local\\QilinBillyHatcherAndroidBuilder", out created))
            {
                if (!created) { MessageBox.Show("The Android builder is already open."); return 1; }
                Application.Run(form);
            }
        }
        return 0;
    }

    static int TestJob(string python)
    {
        using (var job = new Job())
        using (var process = new Process())
        {
            string script = "import sys,subprocess,time;sys.stdin.readline();p=subprocess.Popen([sys.executable,'-c','import time;time.sleep(30)']);print(p.pid,flush=True);time.sleep(30)";
            process.StartInfo = new ProcessStartInfo(python, "-u -c " + Quote(script)) { UseShellExecute = false, CreateNoWindow = true, RedirectStandardInput = true, RedirectStandardOutput = true };
            process.Start();
            try
            {
                job.Assign(process); process.StandardInput.WriteLine("start"); process.StandardInput.Flush();
                int pid = int.Parse(process.StandardOutput.ReadLine());
                job.Dispose();
                if (!process.WaitForExit(5000)) return 1;
                try { using (var grandchild = Process.GetProcessById(pid)) return grandchild.WaitForExit(5000) ? 0 : 2; }
                catch (ArgumentException) { return 0; }
            }
            finally { if (!process.HasExited) process.Kill(); }
        }
    }

    // Windows CRT / CommandLineToArgvW quoting, never a shell command.
    internal static string Quote(string value)
    {
        var result = new StringBuilder("\"");
        int slashes = 0;
        foreach (char ch in value)
        {
            if (ch == '\\') { ++slashes; continue; }
            result.Append('\\', ch == '"' ? slashes * 2 + 1 : slashes);
            result.Append(ch); slashes = 0;
        }
        result.Append('\\', slashes * 2); result.Append('"');
        return result.ToString();
    }
}

internal sealed class Builder : Form
{
    readonly string kit = AppDomain.CurrentDomain.BaseDirectory;
    readonly string root = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "qilin", "billy-android-builder");
    readonly JavaScriptSerializer json = new JavaScriptSerializer { MaxJsonLength = 1048576 };
    readonly TextBox disc = new TextBox(), work = new TextBox(), log = new TextBox();
    readonly Label status = new Label(), requirements = new Label(), result = new Label();
    readonly Button install = new Button(), build = new Button(), stop = new Button(), reveal = new Button(), phone = new Button();
    readonly NumericUpDown jobs = new NumericUpDown();
    readonly ProgressBar progress = new ProgressBar();
    readonly Panel details = new Panel();
    readonly Button save = new Button();
    readonly object logLock = new object();
    Process child;
    Job job;
    bool busy, ready, smoke, sawBuilt;
    volatile bool closing;
    int logWriteFailed;
    bool completeKit = true;
    volatile bool cancelled;
    volatile HttpWebRequest activeDownload;
    string failure;
    readonly List<Button> browseButtons = new List<Button>();
    string apk;
    string operation, lastProject;
    bool restoring;
    string Version { get { return File.Exists(Path.Combine(kit, "VERSION")) ? File.ReadAllText(Path.Combine(kit, "VERSION")).Trim() : "new"; } }
    string logFile { get { return Path.Combine(root, "builder.log"); } }

    public Builder(string rootOverride = null)
    {
        if (rootOverride != null) root = Path.GetFullPath(rootOverride);
        Text = "Set up Billy Hatcher for Android";
        Icon = System.Drawing.Icon.ExtractAssociatedIcon(Application.ExecutablePath);
        Font = new Font("Segoe UI", 10F); BackColor = Color.FromArgb(246, 248, 252);
        ClientSize = new Size(860, 660); MinimumSize = new Size(760, 620);
        StartPosition = FormStartPosition.CenterScreen; AutoScaleMode = AutoScaleMode.Dpi;
        var page = new FlowLayoutPanel { Dock = DockStyle.Fill, Padding = new Padding(22), FlowDirection = FlowDirection.TopDown, WrapContents = false, AutoScroll = true };
        Controls.Add(page);
        page.Controls.Add(new Label { Text = "Billy Hatcher for Android", Font = new Font(Font.FontFamily, 22, FontStyle.Bold), AutoSize = true });
        page.Controls.Add(new Label { Text = "Use this Windows PC to create the app for your phone.", AutoSize = true, Margin = new Padding(3, 4, 3, 12) });
        page.Controls.Add(new Label { Text = "PC: 64-bit Windows (Intel / AMD). Phone: Android 13+, ARM64, Vulkan 1.3.\nExperimental Android build. Your game files stay on this PC.", AutoSize = true, Margin = new Padding(3, 0, 3, 14) });

        var game = Card("1  Choose your Billy Hatcher disc image", 96); page.Controls.Add(game);
        var gamePath = PathRow(disc, BrowseDisc); gamePath.SetBounds(14, 42, 760, 34); gamePath.Dock = DockStyle.None; gamePath.Anchor = AnchorStyles.Top | AnchorStyles.Left | AnchorStyles.Right;
        game.Controls.Add(gamePath);

        var create = Card("2  Create the Android app", 136); page.Controls.Add(create);
        requirements.Text = "Setup is automatic. Missing tools are downloaded when you create the app.";
        requirements.SetBounds(14, 39, 755, 24); requirements.Anchor = AnchorStyles.Top | AnchorStyles.Left | AnchorStyles.Right; create.Controls.Add(requirements);
        build.Text = "Create Android app"; build.SetBounds(14, 78, 205, 38); build.BackColor = Color.FromArgb(218, 233, 253);
        stop.Text = "Stop"; stop.SetBounds(230, 78, 85, 38); create.Controls.Add(build); create.Controls.Add(stop);

        var finish = Card("3  Install on your phone", 164); page.Controls.Add(finish);
        result.Text = "Your app will appear here when it is ready."; result.SetBounds(14, 37, 755, 53); result.Anchor = AnchorStyles.Top | AnchorStyles.Left | AnchorStyles.Right; finish.Controls.Add(result);
        save.Text = "Save Android app..."; save.SetBounds(14, 103, 190, 36);
        reveal.Text = "Open app folder"; reveal.SetBounds(215, 103, 155, 36);
        phone.Text = "Install by USB..."; phone.SetBounds(381, 103, 155, 36);
        finish.Controls.Add(save); finish.Controls.Add(reveal); finish.Controls.Add(phone);

        var activity = new TableLayoutPanel { Width = 795, Height = 34, ColumnCount = 2, Margin = new Padding(3, 8, 3, 2) };
        activity.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100)); activity.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute, 120));
        status.Text = "Choose your own USA game image (.iso, .gcm, .ciso, .gcz, .rvz or .wia)."; status.Dock = DockStyle.Fill;
        progress.Visible = false; progress.Dock = DockStyle.Fill; activity.Controls.Add(status, 0, 0); activity.Controls.Add(progress, 1, 0); page.Controls.Add(activity);
        var options = new LinkLabel { UseMnemonic = false, Text = "Options & build details", AutoSize = true, Margin = new Padding(3, 7, 3, 5) };
        page.Controls.Add(options);
        details.Width = 795; details.Height = 300; details.Visible = false; page.Controls.Add(details);
        details.Controls.Add(new Label { Text = "Custom build folder (leave empty for automatic setup)", AutoSize = true, Location = new Point(0, 0) });
        var workPath = PathRow(work, BrowseWork); workPath.Dock = DockStyle.None; workPath.SetBounds(0, 25, 785, 33); workPath.Anchor = AnchorStyles.Top | AnchorStyles.Left | AnchorStyles.Right; details.Controls.Add(workPath);
        details.Controls.Add(new Label { Text = "Build jobs:", AutoSize = true, Location = new Point(0, 73) });
        jobs.Minimum = 1; jobs.Maximum = 8; jobs.Value = 2; jobs.SetBounds(85, 68, 52, 30); details.Controls.Add(jobs);
        details.Controls.Add(new Label { Text = "Use 1 on a low-memory PC.", AutoSize = true, Location = new Point(148, 73) });
        install.Text = "Install dependencies"; install.SetBounds(0, 105, 185, 34); details.Controls.Add(install);
        var openLog = new Button { Text = "Open log", Bounds = new Rectangle(195, 105, 110, 34) }; details.Controls.Add(openLog);
        log.Multiline = true; log.ReadOnly = true; log.ScrollBars = ScrollBars.Both; log.WordWrap = false;
        log.Font = new Font("Consolas", 9F); log.BackColor = Color.White; log.SetBounds(0, 148, 785, 145); log.Anchor = AnchorStyles.Top | AnchorStyles.Left | AnchorStyles.Right; details.Controls.Add(log);
        options.LinkClicked += delegate { details.Visible = !details.Visible; options.Text = details.Visible ? "Hide options & build details" : "Options & build details"; };
        page.SizeChanged += delegate {
            int width = Math.Max(690, page.ClientSize.Width - page.Padding.Horizontal - SystemInformation.VerticalScrollBarWidth - 6);
            game.Width = create.Width = finish.Width = activity.Width = details.Width = width;
        };
        install.Click += delegate { InstallTools(); };
        build.Click += delegate { CreateApp(); };
        stop.Click += delegate { Cancel(); };
        save.Click += delegate { SaveApp(); };
        reveal.Click += delegate { Open(Path.GetDirectoryName(apk)); };
        openLog.Click += delegate { if (File.Exists(logFile)) Open(logFile); };
        phone.Click += delegate
        {
            if (MessageBox.Show(this, "Connect one phone by USB and enable USB debugging in its Developer options. Unlock the phone and accept its authorisation prompt.\n\nPrefer copying the app yourself? Use Save Android app instead.\n\nInstall on the connected phone now?", "Install by USB", MessageBoxButtons.OKCancel) == DialogResult.OK)
                StartBackend("install-apk", new[] { "--apk", apk });
        };
        RestoreSettings();
        disc.TextChanged += delegate { if (!restoring) { apk = null; failure = null; result.Text = "Create the app for this game image, then save it to your phone."; SaveSettings(); } Buttons(); };
        work.TextChanged += delegate { if (!restoring) SaveSettings(); };
        jobs.ValueChanged += delegate { if (!restoring) SaveSettings(); };
        AllowDrop = true;
        DragEnter += delegate(object sender, DragEventArgs e) { if (!busy && e.Data.GetDataPresent(DataFormats.FileDrop)) e.Effect = DragDropEffects.Copy; };
        DragDrop += delegate(object sender, DragEventArgs e) { var paths = e.Data.GetData(DataFormats.FileDrop) as string[]; if (!busy && paths != null && paths.Length == 1) disc.Text = paths[0]; };
        Shown += delegate
        {
            if (smoke) return;
            completeKit = File.Exists(Path.Combine(kit, "VERSION")) && File.Exists(Path.Combine(kit, "dependencies.json")) &&
                          File.Exists(Path.Combine(kit, "android_setup.py")) && File.Exists(Path.Combine(kit, "lib", "libbilly_android_kit.a")) &&
                          File.Exists(Path.Combine(kit, "desktop-tools", "qilin.exe"));
            if (!completeKit) { requirements.Text = "Extract the whole Android setup ZIP first."; status.Text = "Open the builder from the extracted folder, not from inside the ZIP."; Buttons(); return; }
            if (HasCurrentPython()) StartBackend("check", new string[0]);
        };
        FormClosing += delegate(object sender, FormClosingEventArgs e)
        {
            if (busy && MessageBox.Show(this, "Stop the current operation and close?", Text, MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes) { e.Cancel = true; return; }
            SaveSettings(); closing = true; Cancel();
        };
        Buttons();
    }

    Panel Card(string title, int height)
    {
        var panel = new Panel { Width = 795, Height = height, BackColor = Color.White, Margin = new Padding(3, 0, 3, 10) };
        panel.Controls.Add(new Label { Text = title, AutoSize = true, Font = new Font(Font, FontStyle.Bold), Location = new Point(14, 12) });
        return panel;
    }

    Control PathRow(TextBox box, EventHandler browse)
    {
        var row = new TableLayoutPanel { Dock = DockStyle.Fill, ColumnCount = 2 };
        row.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100)); row.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute, 105));
        box.Dock = DockStyle.Fill; var button = new Button { Text = "Browse...", Dock = DockStyle.Fill }; button.Click += browse; browseButtons.Add(button);
        row.Controls.Add(box, 0, 0); row.Controls.Add(button, 1, 0); return row;
    }

    static readonly string[] DiscTypes = { ".iso", ".gcm", ".ciso", ".gcz", ".rvz", ".wia", ".zip", ".7z", ".tgc", ".gz", ".xz", ".zst", ".bz2", ".001", ".part1", ".z01" };
    void BrowseDisc(object sender, EventArgs args)
    {
        if (busy) return;
        using (var picker = new OpenFileDialog { Title = "Choose your USA Billy Hatcher disc", Filter = "GameCube disc image|*.iso;*.gcm;*.ciso;*.gcz;*.rvz;*.wia;*.zip;*.7z;*.tgc;*.gz;*.xz;*.zst;*.bz2;*.001;*.part1;*.z01|All files|*.*", CheckFileExists = true })
            if (picker.ShowDialog(this) == DialogResult.OK) { disc.Text = picker.FileName; Buttons(); }
    }
    void BrowseWork(object sender, EventArgs args)
    {
        if (busy) return;
        using (var picker = new FolderBrowserDialog { Description = "Choose a new folder, or your previous Android build folder", ShowNewFolderButton = true })
            if (picker.ShowDialog(this) == DialogResult.OK) work.Text = picker.SelectedPath;
    }
    string Python { get { return Path.Combine(root, "python", "python.exe"); } }
    void Ui(Action action)
    {
        if (closing || IsDisposed || !IsHandleCreated) return;
        try { BeginInvoke((Action)delegate { if (!closing && !IsDisposed) action(); }); }
        catch (InvalidOperationException) { if (!closing && !IsDisposed && IsHandleCreated) throw; }
    }
    void Buttons()
    {
        foreach (var button in browseButtons) button.Enabled = !busy;
        install.Enabled = !busy && completeKit; disc.ReadOnly = busy; work.ReadOnly = busy; jobs.Enabled = !busy;
        string extension; try { extension = Path.GetExtension(disc.Text).ToLowerInvariant(); } catch (ArgumentException) { extension = ""; }
        build.Enabled = !busy && completeKit && File.Exists(disc.Text) && Array.IndexOf(DiscTypes, extension) >= 0;
        build.Text = failure != null ? "Try again" : apk != null ? "Create again" : "Create Android app";
        stop.Enabled = busy; reveal.Enabled = !busy && apk != null && File.Exists(apk);
        save.Enabled = reveal.Enabled;
        phone.Enabled = reveal.Enabled && ready;
    }
    void Busy(bool value) { busy = value; progress.Visible = value; progress.Style = value ? ProgressBarStyle.Marquee : ProgressBarStyle.Blocks; Buttons(); }
    void Append(string text)
    {
        string displayed = text;
        try
        {
            lock (logLock) { Directory.CreateDirectory(root); File.AppendAllText(logFile, text + Environment.NewLine, Encoding.UTF8); }
            Interlocked.Exchange(ref logWriteFailed, 0);
        }
        catch (IOException error) { displayed = LogFallback(text, error); }
        catch (UnauthorizedAccessException error) { displayed = LogFallback(text, error); }
        Ui(delegate { if (log.TextLength > 150000) log.Text = log.Text.Substring(log.TextLength - 80000); log.AppendText(displayed + Environment.NewLine); });
    }
    string LogFallback(string text, Exception error)
    {
        return Interlocked.Exchange(ref logWriteFailed, 1) == 0
            ? "Could not write the build log: " + error.Message + Environment.NewLine + text : text;
    }
    void Open(string path) { try { Process.Start(new ProcessStartInfo(path) { UseShellExecute = true }); } catch (Exception error) { MessageBox.Show(this, error.Message); } }

    void InstallTools()
    {
        Prepare("install", new string[0]);
    }

    void CreateApp()
    {
        var args = new List<string> { "--disc", disc.Text, "--jobs", jobs.Value.ToString() };
        if (!string.IsNullOrWhiteSpace(work.Text)) { args.Add("--work"); args.Add(work.Text); }
        Prepare("create", args.ToArray());
    }

    void Prepare(string action, string[] extra)
    {
        if (busy) return;
        if ((!ready || action == "install") && MessageBox.Show(this,
            "This PC may need several GB of build tools. Setup downloads missing tools automatically and keeps them for next time. Your game is never uploaded.\n\nContinue?",
            "Prepare this PC", MessageBoxButtons.OKCancel, MessageBoxIcon.Information) != DialogResult.OK) return;
        if (action == "create") SaveSettings();
        if (HasCurrentPython()) { StartBackend(action, extra); return; }
        cancelled = false; failure = null; Busy(true); status.Text = "Preparing this PC for Android setup...";
        Task.Run(delegate
        {
            try { EnsurePython(); Ui(delegate { Busy(false); if (!cancelled) StartBackend(action, extra); else status.Text = "Stopped. Click Create Android app to continue later."; }); }
            catch (Exception error) { Append(error.Message); Ui(delegate { failure = cancelled ? null : error.Message; Busy(false); status.Text = cancelled ? "Stopped. You can retry setup." : "Could not prepare this PC. Open build details and try again."; details.Visible = !cancelled; }); }
        });
    }

    void SaveApp()
    {
        using (var picker = new SaveFileDialog { Title = "Save the app to copy to your phone", FileName = "BillyHatcher-Android.apk", Filter = "Android app (*.apk)|*.apk", DefaultExt = "apk", AddExtension = true, OverwritePrompt = true })
        {
            if (picker.ShowDialog(this) != DialogResult.OK) return;
            try {
                if (!string.Equals(Path.GetFullPath(apk), Path.GetFullPath(picker.FileName), StringComparison.OrdinalIgnoreCase))
                    SaveApkCopy(apk, picker.FileName);
                status.Text = "Saved. Copy BillyHatcher-Android.apk to your phone and tap it to install.";
            } catch (Exception error) { MessageBox.Show(this, error.Message, "Could not save the app"); }
        }
    }

    static void SaveApkCopy(string source, string destination)
    {
        string temporary = Path.Combine(Path.GetDirectoryName(Path.GetFullPath(destination)), ".qilin-apk-" + Guid.NewGuid().ToString("N") + ".tmp");
        try
        {
            File.Copy(source, temporary, false);
            PublishFile(temporary, destination);
        }
        finally
        {
            if (File.Exists(temporary)) File.Delete(temporary);
        }
    }

    static void PublishFile(string source, string destination)
    {
        if (File.Exists(destination)) File.Replace(source, destination, null);
        else File.Move(source, destination);
    }

    void RestoreSettings()
    {
        restoring = true;
        try {
            string file = Path.Combine(root, "settings.json");
            if (!File.Exists(file)) return;
            var values = json.Deserialize<Dictionary<string, object>>(File.ReadAllText(file));
            if (values.ContainsKey("disc")) disc.Text = Convert.ToString(values["disc"]);
            if (values.ContainsKey("work")) work.Text = Convert.ToString(values["work"]);
            if (values.ContainsKey("jobs")) jobs.Value = Math.Max(1, Math.Min(8, Convert.ToInt32(values["jobs"])));
            if (values.ContainsKey("version") && Convert.ToString(values["version"]) == Version && values.ContainsKey("apk")) {
                string previous = Convert.ToString(values["apk"]);
                if (File.Exists(previous)) { apk = previous; AppReady(); }
            }
        } catch (Exception error) { Append("Could not restore setup choices: " + error.Message); }
        finally { restoring = false; }
    }
    void SaveSettings()
    {
        try {
            Directory.CreateDirectory(root);
            string file = Path.Combine(root, "settings.json"), temporary = file + ".new";
            File.WriteAllText(temporary, json.Serialize(new { disc = disc.Text, work = work.Text, jobs = (int)jobs.Value, apk = apk, version = Version, project = lastProject }), Encoding.UTF8);
            if (File.Exists(file)) File.Replace(temporary, file, null); else File.Move(temporary, file);
        } catch (Exception error) { Append("Could not save setup choices: " + error.Message); }
    }
    void AppReady()
    {
        result.Text = "Save BillyHatcher-Android.apk. Copy it and your game image to your phone.\nTap the APK to install, then open Billy Hatcher, choose your game image and tap Play.";
        status.Text = "Your Android app is ready. Continue with step 3.";
    }

    Dictionary<string, object> PythonDownload()
    {
        var manifest = json.Deserialize<Dictionary<string, object>>(File.ReadAllText(Path.Combine(kit, "dependencies.json")));
        return (Dictionary<string, object>)manifest["python"];
    }

    bool HasCurrentPython()
    {
        try { return HasCurrentPython(PythonDigest(PythonDownload())); }
        catch (Exception) { return false; }  // EnsurePython reports manifest or filesystem errors.
    }

    bool HasCurrentPython(string expected)
    {
        string marker = Path.Combine(root, "python", ".installed-sha256");
        return expected != null && expected.Length == 64 && File.Exists(Python) && File.Exists(marker) && File.ReadAllText(marker) == expected;
    }

    static string PythonDigest(Dictionary<string, object> info)
    {
        object value;
        string digest = info.TryGetValue("sha256", out value) ? value as string : null;
        if (digest == null || digest.Length != 64)
            throw new InvalidDataException("The Python download has no SHA-256 digest.");
        foreach (char character in digest)
            if (!Uri.IsHexDigit(character)) throw new InvalidDataException("The Python download has an invalid SHA-256 digest.");
        return digest.ToLowerInvariant();
    }

    void EnsurePython()
    {
        if (cancelled) throw new OperationCanceledException("Setup stopped. You can retry it.");
        var python = PythonDownload();
        string expected = PythonDigest(python);
        Uri url;
        object rawUrl;
        if (!python.TryGetValue("url", out rawUrl) || !Uri.TryCreate(rawUrl as string, UriKind.Absolute, out url) ||
            url.Scheme != Uri.UriSchemeHttps || url.Host != "www.python.org")
            throw new InvalidDataException("The Python download information is invalid.");
        if (HasCurrentPython(expected)) return;
        Directory.CreateDirectory(root);
        string archive = Path.Combine(root, "python.zip");
        string partial = archive + "." + Guid.NewGuid().ToString("N") + ".part";
        if (!File.Exists(archive) || Hash(archive) != expected)
        {
            ServicePointManager.SecurityProtocol = SecurityProtocolType.Tls12;
            try
            {
                var request = WebRequest.CreateHttp(url); activeDownload = request; request.UserAgent = "Qilin-Android-Builder/1.0"; request.Timeout = 90000; request.ReadWriteTimeout = 90000;
                if (cancelled) throw new OperationCanceledException("Setup stopped. You can retry it.");
                using (var response = request.GetResponse())
                using (var input = response.GetResponseStream())
                using (var output = new FileStream(partial, FileMode.CreateNew, FileAccess.Write))
                {
                    byte[] buffer = new byte[65536]; int count; long received = 0;
                    while ((count = input.Read(buffer, 0, buffer.Length)) > 0)
                    {
                        if (cancelled) throw new Exception("Download stopped.");
                        output.Write(buffer, 0, count); received += count;
                        long total = response.ContentLength;
                        Ui(delegate { status.Text = "Downloading Python: " + (received / 1048576) + " MB"; if (total > 0) { progress.Style = ProgressBarStyle.Blocks; progress.Value = (int)Math.Min(100, received * 100 / total); } });
                    }
                }
                if (Hash(partial) != expected) throw new Exception("The setup download could not be verified. Click Try again to retry.");
                PublishFile(partial, archive);
            }
            finally { activeDownload = null; if (File.Exists(partial)) File.Delete(partial); }
        }
        string stage = Path.Combine(root, ".python-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(stage);
        try
        {
            using (var zip = ZipFile.OpenRead(archive))
            {
                string prefix = Path.GetFullPath(stage) + Path.DirectorySeparatorChar;
                foreach (var entry in zip.Entries)
                {
                    if (cancelled) throw new OperationCanceledException("Setup stopped. You can retry it.");
                    string destination = Path.GetFullPath(Path.Combine(stage, entry.FullName));
                    if (!destination.StartsWith(prefix, StringComparison.OrdinalIgnoreCase)) throw new Exception("The Python archive contains an unsafe path.");
                    if (entry.Name.Length == 0) Directory.CreateDirectory(destination);
                    else { Directory.CreateDirectory(Path.GetDirectoryName(destination)); entry.ExtractToFile(destination, false); }
                }
            }
            if (cancelled) throw new OperationCanceledException("Setup stopped. You can retry it.");
            if (!File.Exists(Path.Combine(stage, "python.exe"))) throw new Exception("Python could not be installed.");
            File.WriteAllText(Path.Combine(stage, ".installed-sha256"), expected);
            string target = Path.Combine(root, "python");
            // Preserve an earlier install until the staged copy is ready.
            string previous = null;
            if (Directory.Exists(target))
            {
                previous = Path.Combine(root, "python-incomplete-" + Guid.NewGuid().ToString("N"));
                Directory.Move(target, previous);
            }
            try { Directory.Move(stage, target); }
            catch
            {
                if (previous != null && !Directory.Exists(target)) Directory.Move(previous, target);
                throw;
            }
            if (previous != null)
            {
                try { Directory.Delete(previous, true); }
                catch (IOException error) { Append("Could not remove the previous Python installation: " + error.Message); }
                catch (UnauthorizedAccessException error) { Append("Could not remove the previous Python installation: " + error.Message); }
            }
        }
        finally
        {
            if (Directory.Exists(stage)) Directory.Delete(stage, true);
        }
    }
    static string Hash(string file) { using (var sha = SHA256.Create()) using (var stream = File.OpenRead(file)) return BitConverter.ToString(sha.ComputeHash(stream)).Replace("-", "").ToLowerInvariant(); }

    void StartBackend(string action, string[] extra)
    {
        if (busy) return;
        if (!File.Exists(Python)) { status.Text = "Click Install dependencies first."; return; }
        operation = action;
        sawBuilt = false;
        failure = null; cancelled = false; Busy(true); status.Text = action == "check" ? "Checking this PC..." : "Preparing your Android app...";
        var args = new List<string> { "-X", "utf8", "-u", Path.Combine(kit, "android_setup.py"), action, "--root", root, "--handshake" };
        args.AddRange(extra);
        var command = new StringBuilder(); foreach (string arg in args) { if (command.Length > 0) command.Append(' '); command.Append(Program.Quote(arg)); }
        try
        {
            job = new Job();
            child = new Process { StartInfo = new ProcessStartInfo(Python, command.ToString()) {
                WorkingDirectory = kit, UseShellExecute = false, CreateNoWindow = true,
                RedirectStandardInput = true, RedirectStandardOutput = true, RedirectStandardError = true,
                StandardOutputEncoding = Encoding.UTF8, StandardErrorEncoding = Encoding.UTF8 } };
            var running = child;
            child.StartInfo.EnvironmentVariables["PYTHONIOENCODING"] = "utf-8";
            child.OutputDataReceived += delegate(object sender, DataReceivedEventArgs e)
            {
                if (e.Data != null) Ui(delegate { if (child == running && !cancelled) Protocol(e.Data); });
            };
            child.ErrorDataReceived += delegate(object sender, DataReceivedEventArgs e) { if (e.Data != null) Append(e.Data); };
            child.Exited += delegate
            {
                int code;
                try { running.WaitForExit(); code = running.ExitCode; } catch (InvalidOperationException) { return; }
                Ui(delegate
                {
                    if (child != running) return;
                    if (job != null) { job.Dispose(); job = null; }
                    running.Dispose();
                    child = null;
                    if (cancelled)
                        status.Text = "Stopped. Click Create Android app to continue later.";
                    else if (code != 0 || (operation == "create" && !sawBuilt))
                    {
                        failure = failure ?? (code == 0
                            ? "The build did not report an Android app. Open build details and try again."
                            : "Could not finish. Open build details and try again.");
                        status.Text = failure;
                        details.Visible = true;
                    }
                    else if (operation == "create") AppReady();
                    Busy(false);
                });
            };
            child.Start(); job.Assign(child);
            child.BeginOutputReadLine(); child.BeginErrorReadLine();
            child.EnableRaisingEvents = true;
            // Start reading before allowing the backend to run and exit.
            child.StandardInput.WriteLine("start"); child.StandardInput.Flush();
        }
        catch (Exception error)
        {
            if (job != null) { job.Dispose(); job = null; }
            if (child != null) { try { if (!child.HasExited) child.Kill(); } catch (InvalidOperationException) {} child.Dispose(); child = null; }
            Append(error.Message); Busy(false); status.Text = "Could not start the build tools - see log.";
        }
    }

    static object ProtocolField(Dictionary<string, object> item, string name)
    {
        object field;
        return item.TryGetValue(name, out field) ? field : null;
    }

    void Protocol(string line)
    {
        Dictionary<string, object> item;
        try { item = json.Deserialize<Dictionary<string, object>>(line); }
        catch (ArgumentException) { Append(line); return; }
        catch (InvalidOperationException) { Append(line); return; }
        if (item == null) return;
        string type = ProtocolField(item, "type") as string;
        string message = ProtocolField(item, "message") as string;
        if (type == "check")
        {
            object available = ProtocolField(item, "ready");
            if (!(available is bool)) { Append("Ignored an invalid readiness result."); return; }
            ready = (bool)available;
            requirements.Text = ready ? "This PC is ready. Your game image will be checked before creating the app." : "Missing tools will be installed automatically when you create the app.";
            if (operation == "check") status.Text = apk != null ? "Your saved Android app is ready. Continue with step 3." : "Choose your game, then click Create Android app.";
            Buttons();
        }
        else if ((type == "status" || type == "error") && message != null) { status.Text = message; if (type == "error") failure = status.Text; Append(message); if (busy && type == "status") { progress.Style = ProgressBarStyle.Marquee; progress.Value = 0; } }
        else if (type == "log" && message != null) Append(message);
        else if (type == "download")
        {
            long total, received;
            if (long.TryParse(Convert.ToString(ProtocolField(item, "total")), out total) && total > 0 &&
                long.TryParse(Convert.ToString(ProtocolField(item, "received")), out received) && received >= 0)
            {
                progress.Style = ProgressBarStyle.Blocks;
                progress.Value = (int)(100m * Math.Min(received, total) / total);
            }
        }
        else if (type == "project")
        {
            string folder = ProtocolField(item, "work") as string;
            if (!string.IsNullOrWhiteSpace(folder)) { lastProject = folder; SaveSettings(); }
        }
        else if (type == "built")
        {
            string built = ProtocolField(item, "apk") as string;
            if (!File.Exists(built)) { Append("Ignored a build result without an existing app."); return; }
            apk = built;
            sawBuilt = true;
            AppReady();
            SaveSettings();
        }
        else if (type == "installed" && message != null) { status.Text = message; result.Text = "Installed. Copy your game image to the phone.\nOpen Billy Hatcher, choose your game image, then tap Play."; }
        else if (type == "license")
        {
            string terms = ProtocolField(item, "text") as string;
            var running = child;
            if (string.IsNullOrEmpty(terms) || running == null) return;
            bool accept;
            using (var dialog = new Licence(terms)) accept = dialog.ShowDialog(this) == DialogResult.OK;
            if (child != running || cancelled) return;
            try { running.StandardInput.WriteLine(accept ? "accept" : "decline"); running.StandardInput.Flush(); }
            catch (Exception error) { Append(error.Message); }
        }
    }
    void Cancel() { cancelled = true; var download = activeDownload; if (download != null) download.Abort(); if (job != null) { job.Dispose(); job = null; } }

    public int BootstrapTest() { EnsurePython(); return File.Exists(Python) ? 0 : 1; }

    public int SmokeTest(string folder)
    {
        disc.Clear(); apk = null; failure = null; Buttons();
        smoke = true; Directory.CreateDirectory(folder); ShowInTaskbar = false; Opacity = 0; Show(); Application.DoEvents();
        if (build.Enabled || stop.Enabled || save.Enabled || reveal.Enabled || details.Visible) return 1;
        using (var initial = new Bitmap(Width, Height)) { DrawToBitmap(initial, new Rectangle(Point.Empty, Size)); initial.Save(Path.Combine(folder, "android-builder-setup.png")); }
        string fake = Path.Combine(folder, "example disc & unicode-\u00e9.iso"); File.WriteAllText(fake, "test"); disc.Text = fake;
        if (!build.Enabled) return 2;  // tool setup is automatic, never an extra prerequisite
        Busy(true); if (build.Enabled || install.Enabled || !stop.Enabled) return 3;
        Busy(false); Protocol("{\"type\":\"check\",\"ready\":false,\"missing\":[\"Java 17\"]}"); if (!build.Enabled || save.Enabled) return 4;
        Protocol("{\"type\":\"check\",\"ready\":true,\"missing\":[]}");
        string testApp = Path.Combine(folder, "BillyHatcher-Android.apk"); File.WriteAllText(testApp, "synthetic test, not an APK");
        Protocol(json.Serialize(new { type = "built", apk = testApp })); Buttons();
        if (!save.Enabled || !reveal.Enabled || !phone.Enabled) return 5;
        using (var restored = new Builder(root)) { if (restored.disc.Text != fake || restored.apk != testApp || !restored.save.Enabled) return 6; }
        using (var image = new Bitmap(Width, Height)) { DrawToBitmap(image, new Rectangle(Point.Empty, Size)); image.Save(Path.Combine(folder, "android-builder.png")); }
        File.Delete(fake); File.Delete(testApp); return 0;
    }
}

internal sealed class Licence : Form
{
    public Licence(string text)
    {
        Text = "Review Android SDK licence"; Font = new Font("Segoe UI", 10); Size = new Size(740, 620); MinimumSize = Size; StartPosition = FormStartPosition.CenterParent;
        var terms = new TextBox { Multiline = true, ReadOnly = true, ScrollBars = ScrollBars.Vertical, Dock = DockStyle.Fill, Text = text.Replace("\n", Environment.NewLine) };
        var buttons = new FlowLayoutPanel { Dock = DockStyle.Bottom, Height = 48, FlowDirection = FlowDirection.RightToLeft };
        var accept = new Button { Text = "Accept licence and continue", DialogResult = DialogResult.OK, AutoSize = true };
        var decline = new Button { Text = "Decline", DialogResult = DialogResult.Cancel, AutoSize = true };
        buttons.Controls.Add(accept); buttons.Controls.Add(decline); Controls.Add(terms); Controls.Add(buttons);
        CancelButton = decline; AcceptButton = decline; // no implicit acceptance with Enter
    }
}

internal sealed class Job : IDisposable
{
    [StructLayout(LayoutKind.Sequential)] struct Limits { public long processTime, jobTime; public uint flags; public UIntPtr min, max; public uint processes; public UIntPtr affinity; public uint priority, scheduling; }
    [StructLayout(LayoutKind.Sequential)] struct Io { public ulong reads, writes, other, readBytes, writeBytes, otherBytes; }
    [StructLayout(LayoutKind.Sequential)] struct Extended { public Limits basic; public Io io; public UIntPtr processMemory, jobMemory, peakProcess, peakJob; }
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern IntPtr CreateJobObject(IntPtr attributes, string name);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool SetInformationJobObject(IntPtr job, int type, ref Extended info, uint size);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool AssignProcessToJobObject(IntPtr job, IntPtr process);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr handle);
    IntPtr handle;
    public Job()
    {
        handle = CreateJobObject(IntPtr.Zero, null); var info = new Extended(); info.basic.flags = 0x2000;
        if (handle == IntPtr.Zero || !SetInformationJobObject(handle, 9, ref info, (uint)Marshal.SizeOf(info))) { Dispose(); throw new Exception("Could not create the background build job."); }
    }
    public void Assign(Process process) { if (!AssignProcessToJobObject(handle, process.Handle)) throw new Exception("Could not contain the background tools; the operation was stopped."); }
    public void Dispose() { if (handle != IntPtr.Zero) { CloseHandle(handle); handle = IntPtr.Zero; } }
}
