// SPDX-License-Identifier: GPL-3.0-or-later
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Linq;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading.Tasks;
using System.Windows.Forms;

internal sealed class Dashboard : Form
{
    readonly string folder = AppDomain.CurrentDomain.BaseDirectory;
    readonly Label status = new Label { AutoSize = true, Text = "Stopped" };
    readonly Label address = new Label { AutoSize = true };
    readonly Label pin = new Label { AutoSize = true };
    readonly ComboBox encoders = new ComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Dock = DockStyle.Fill };
    readonly List<string> encoderKeys = new List<string>();
    readonly ComboBox apps = new ComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Dock = DockStyle.Fill };
    readonly List<string> appKeys = new List<string>();
    readonly ListView library = new ListView { View = View.Details, Dock = DockStyle.Fill, FullRowSelect = true,
        MultiSelect = false, HideSelection = false };
    readonly ImageList icons = new ImageList { ImageSize = new Size(32, 32), ColorDepth = ColorDepth.Depth32Bit };
    readonly Button launch = new Button { Text = "Launch", AutoSize = true, Enabled = false };
    readonly Button edit = new Button { Text = "Edit…", AutoSize = true, Enabled = false };
    readonly Button add = new Button { Text = "Add app…", AutoSize = true, Enabled = false };
    List<LauncherApp> catalog = new List<LauncherApp>();
    bool launcherReady;
    readonly string appPreference = Path.Combine(AppLibrary.SettingsDirectory, "dashboard-app.txt");
    readonly string preference = Path.Combine(AppLibrary.SettingsDirectory, "dashboard-encoder.txt");
    bool ready, restart, resumePairing;
    readonly Button run = new Button { AutoSize = true, Text = "Start server" };
    readonly Button pair = new Button { AutoSize = true, Text = "Enable pairing", Enabled = false };
    readonly Button logs = new Button { AutoSize = true, Text = "Show console" };
    readonly TextBox console = new TextBox {
        Dock = DockStyle.Fill, Multiline = true, ReadOnly = true, WordWrap = false,
        ScrollBars = ScrollBars.Both, Font = new Font(FontFamily.GenericMonospace, 9)
    };
    Process server;
    bool listening, pairing, stopping, closing, expanded;
    string error;
    int expandedHeight = 720;
    int collapsedHeight = 520;

    Dashboard()
    {
        Text = "WiVRn Server";
        Icon = Icon.ExtractAssociatedIcon(Application.ExecutablePath);
        Font = SystemFonts.MessageBoxFont;
        StartPosition = FormStartPosition.CenterScreen;
        MinimumSize = new Size(580, 440);
        Size = new Size(740, collapsedHeight);
        var layout = new TableLayoutPanel { Dock = DockStyle.Fill, Padding = new Padding(16), ColumnCount = 1, RowCount = 8 };
        for (int i = 0; i < 5; i++) layout.RowStyles.Add(new RowStyle(SizeType.AutoSize));
        layout.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
        layout.RowStyles.Add(new RowStyle(SizeType.AutoSize));
        layout.RowStyles.Add(new RowStyle(SizeType.Absolute, 0));
        status.Font = new Font(Font.FontFamily, 16, FontStyle.Bold);
        status.MaximumSize = new Size(590, 0);
        pin.Font = new Font(Font.FontFamily, 12, FontStyle.Bold);
        layout.Controls.Add(status, 0, 0);
        layout.Controls.Add(address, 0, 1);
        layout.Controls.Add(pin, 0, 2);
        var buttons = new FlowLayoutPanel { Dock = DockStyle.Fill, AutoSize = true, Padding = new Padding(0, 5, 0, 3) };
        buttons.Controls.AddRange(new Control[] { run, pair, logs });
        layout.Controls.Add(buttons, 0, 3);
        var options = new TableLayoutPanel { Dock = DockStyle.Fill, AutoSize = true, ColumnCount = 3 };
        options.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        options.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
        options.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        options.Controls.Add(new Label { Text = "Video encoder", AutoSize = true, Anchor = AnchorStyles.Left }, 0, 0);
        options.Controls.Add(encoders, 1, 0);
        options.SetColumnSpan(encoders, 2);
        options.Controls.Add(new Label { Text = "App on connect", AutoSize = true, Anchor = AnchorStyles.Left }, 0, 1);
        options.Controls.Add(apps, 1, 1);
        options.SetColumnSpan(apps, 2);
        apps.SelectionChangeCommitted += delegate { SaveApp(); };
        apps.Enabled = false;
        layout.Controls.Add(options, 0, 4);
        library.SmallImageList = icons;
        library.Columns.Add("Application", 210);
        library.Columns.Add("Launch arguments", 170);
        library.Columns.Add("Launch path", 285);
        library.SelectedIndexChanged += delegate { UpdateButtons(); };
        library.DoubleClick += delegate { LaunchSelected(); };
        layout.Controls.Add(library, 0, 5);
        var actions = new FlowLayoutPanel { AutoSize = true, Dock = DockStyle.Fill };
        actions.Controls.AddRange(new Control[] { launch, add, edit });
        launch.Click += delegate { LaunchSelected(); };
        add.Click += delegate { EditApp(null); };
        edit.Click += delegate { if (SelectedApp != null) EditApp(SelectedApp); };
        layout.Controls.Add(actions, 0, 6);
        layout.Controls.Add(console, 0, 7);
        FormClosed += delegate { icons.Dispose(); };
        Controls.Add(layout);
        console.Visible = false;
        run.Click += delegate { if (server == null) StartServer(); else StopServer(); };
        pair.Click += delegate {
            if (!listening || server == null || stopping) return;
            pair.Enabled = false;
            try { server.StandardInput.WriteLine(pairing ? "D" : "P"); server.StandardInput.Flush(); }
            catch (IOException ex) { Append(ex.Message); }
        };
        logs.Click += delegate { ShowConsole(!expanded); };
        run.Enabled = encoders.Enabled = false;
        encoders.SelectionChangeCommitted += delegate {
            try {
                Directory.CreateDirectory(Path.GetDirectoryName(preference));
                File.WriteAllText(preference, encoderKeys[encoders.SelectedIndex]);
            } catch (Exception ex) { Append(ex.Message); }
            RestartListener();
        };
        Shown += async delegate {
            status.Text = "Detecting hardware encoders…";
            string[] lines = new string[0];
            try { lines = await Task.Run(() => ReadServerList("--list-amf-encoders")); }
            catch (Exception ex) { if (!IsDisposed) Append("Encoder detection: " + ex.Message); }
            if (IsDisposed || closing) return;
            string lastAdapter = null;
            foreach (string line in lines) {
                var fields = line.TrimEnd('\r').Split('\t');
                if (fields.Length != 4 || fields[0] != "AMD-AMF") continue;
                if (fields[1] != lastAdapter) {
                    AddEncoder(fields[1] + "/auto", fields[2] + " · Automatic");
                    lastAdapter = fields[1];
                }
                string label = fields[3] == "h265" ? "HEVC (H.265)" : fields[3] == "h264" ? "H.264" : "AV1";
                AddEncoder(fields[1] + "/" + fields[3], fields[2] + " · " + label);
            }
            AddEncoder("config", "Server configuration");
            AddEncoder("x264", "CPU · H.264 (x264)");
            int selected = 0;
            try { if (File.Exists(preference)) selected = Math.Max(0, encoderKeys.IndexOf(File.ReadAllText(preference).Trim())); }
            catch (IOException ex) { Append(ex.Message); }
            encoders.SelectedIndex = selected;
            try {
                string json = await Task.Run(() => ReadServerOutput("--application-catalog"));
                if (IsDisposed || closing) return;
                catalog = AppLibrary.Parse(json);
                string key = LoadAppPreference();
                ShowApps(key, key);
                apps.Enabled = add.Enabled = true;
            } catch (Exception ex) {
                if (IsDisposed || closing) return;
                Append("Application discovery: " + ex.Message);
                ShowApps("config", null);
                ShowConsole(true);
            }
            ready = run.Enabled = true;
            StartServer();
        };
        FormClosing += delegate(object sender, FormClosingEventArgs e) {
            if (server == null) return;
            e.Cancel = true;
            closing = true;
            StopServer();
        };
    }

    void ShowConsole(bool show)
    {
        if (show == expanded) return;
        if (show) collapsedHeight = Height; else expandedHeight = Height;
        ((TableLayoutPanel)console.Parent).RowStyles[7].Height = show ? 180 : 0;
        expanded = console.Visible = show;
        Height = show ? Math.Max(expandedHeight, collapsedHeight + 180) : collapsedHeight;
        logs.Text = show ? "Hide console" : "Show console";
    }

    void AddEncoder(string key, string label)
    {
        encoderKeys.Add(key);
        encoders.Items.Add(label);
    }

    void RestartListener()
    {
        if (server == null || !listening || stopping) return;
        restart = true;
        resumePairing = pairing;
        StopServer();
    }

    void AddApp(string key, string label)
    {
        appKeys.Add(key);
        apps.Items.Add(label);
    }

    string LoadAppPreference()
    {
        string fallback = File.Exists(Path.Combine(folder, "quest-lan.json")) ? "none" : "config";
        if (!File.Exists(appPreference)) return fallback;
        string[] saved = File.ReadAllLines(appPreference);
        if (saved.Length == 0) return fallback;
        string key = saved[0];
        if (saved.Length >= 3 && File.Exists(saved[1])) {
            var old = catalog.Find(a => String.Equals(a.exec, saved[1], StringComparison.OrdinalIgnoreCase));
            // A Steam URL entry can represent the same installed game as the old Browse selection.
            if (old == null) {
                for (var dir = Directory.GetParent(saved[1]); dir != null && dir.Parent != null; dir = dir.Parent) {
                    if (!String.Equals(dir.Parent.Name, "common", StringComparison.OrdinalIgnoreCase) || dir.Parent.Parent == null) continue;
                    old = catalog.Find(a => {
                        if (!Regex.IsMatch(a.id, @"^\d+$") || !a.exec.StartsWith("steam://")) return false;
                        var manifest = Path.Combine(dir.Parent.Parent.FullName, "appmanifest_" + a.id + ".acf");
                        return File.Exists(manifest) && Regex.IsMatch(File.ReadAllText(manifest),
                            @"""installdir""\s+""" + Regex.Escape(dir.Name) + @"""", RegexOptions.IgnoreCase);
                    });
                    break;
                }
            }
            var entry = new LauncherApp { id = old == null ? "custom.legacy" : old.id,
                name = old == null ? Path.GetFileNameWithoutExtension(saved[1]) : old.name,
                exec = saved[1], arguments = saved[2], icon = old == null ? saved[1] : old.icon };
            AppLibrary.Save(entry, old);
            catalog.RemoveAll(a => a.id == entry.id);
            catalog.Add(entry);
            if (key == "custom") key = entry.id;
            File.WriteAllLines(appPreference, new[] { key });
        }
        return key;
    }

    LauncherApp SelectedApp { get { return library.SelectedItems.Count == 1 ? (LauncherApp)library.SelectedItems[0].Tag : null; } }

    void ShowApps(string startup, string selection)
    {
        catalog.Sort((a, b) => StringComparer.CurrentCultureIgnoreCase.Compare(a.name, b.name));
        library.BeginUpdate();
        apps.BeginUpdate();
        library.Items.Clear(); icons.Images.Clear(); apps.Items.Clear(); appKeys.Clear();
        AddApp("none", "Choose in headset");
        foreach (var app in catalog) {
            using (var image = AppLibrary.Thumbnail(app)) {
                // Materialize the image list handle before disposing the source bitmap.
                var handle = icons.Handle;
                icons.Images.Add(app.id, image);
            }
            AddApp(app.id, app.name);
            var row = new ListViewItem(new[] {app.name, app.arguments, app.exec}) { Tag = app, ImageKey = app.id };
            library.Items.Add(row);
            if (app.id == selection) { row.Selected = row.Focused = true; row.EnsureVisible(); }
        }
        AddApp("config", "Server configuration");
        apps.SelectedIndex = Math.Max(0, appKeys.IndexOf(startup));
        apps.EndUpdate(); library.EndUpdate();
        UpdateButtons();
    }

    void SaveApp()
    {
        try {
            Directory.CreateDirectory(Path.GetDirectoryName(appPreference));
            File.WriteAllLines(appPreference, new[] { appKeys[apps.SelectedIndex] });
        } catch (Exception ex) { Append(ex.Message); }
        Append("App on next connection: " + apps.Text);
        RestartListener();
    }

    void EditApp(LauncherApp old)
    {
        var app = AppLibrary.Edit(this, old);
        if (app == null) return;
        try {
            AppLibrary.Save(app, old);
            catalog.RemoveAll(a => a.id == app.id);
            catalog.Add(app);
            ShowApps(appKeys[apps.SelectedIndex], app.id);
        } catch (Exception ex) { MessageBox.Show(this, ex.Message, "Could not save application"); }
    }

    void UpdateButtons()
    {
        edit.Enabled = SelectedApp != null;
        launch.Enabled = launcherReady && !stopping && server != null && SelectedApp != null;
    }

    void LaunchSelected()
    {
        if (!launch.Enabled || SelectedApp == null) return;
        try {
            server.StandardInput.WriteLine("launch " + SelectedApp.id);
            server.StandardInput.Flush();
            Append("Launch requested: " + SelectedApp.name);
        } catch (Exception ex) { Append(ex.Message); }
    }

    string[] ReadServerList(string option) { return ReadServerOutput(option).Split('\n'); }

    string ReadServerOutput(string option)
    {
        var info = new ProcessStartInfo(Path.Combine(folder, "wivrn-server.exe"), option) {
            WorkingDirectory = folder, UseShellExecute = false, CreateNoWindow = true,
            RedirectStandardOutput = true, StandardOutputEncoding = Encoding.UTF8
        };
        using (var probe = Process.Start(info)) {
            var output = probe.StandardOutput.ReadToEndAsync();
            if (!probe.WaitForExit(20000)) {
                probe.Kill();
                throw new TimeoutException(option + " timed out.");
            }
            if (probe.ExitCode != 0) throw new IOException(option + " exited with code " + probe.ExitCode);
            return output.GetAwaiter().GetResult();
        }
    }

    void Append(string line)
    {
        // Keep recent sessions available for copying, even after a failed launch.
        if (console.TextLength > 256000) {
            console.Select(0, 64000);
            console.SelectedText = "";
        }
        console.AppendText(line + Environment.NewLine);
    }

    void SetPairing(bool enabled)
    {
        pairing = enabled;
        if (!enabled) pin.Text = "";
        pair.Text = enabled ? "Disable pairing" : "Enable pairing";
        pair.Enabled = listening && !stopping;
        encoders.Enabled = ready && !stopping && (listening || server == null);
    }

    void Received(string line)
    {
        Append(line);
        if (stopping) return;
        var bind = Regex.Match(line, @"^Listening for a headset on (.+) port (\d+)");
        var code = Regex.Match(line, @"^To pair a new headset use PIN code: (\d{6})$");
        if (bind.Success) {
            listening = true;
            address.Text = bind.Groups[1].Value + "  ·  Port " + bind.Groups[2].Value;
            status.Text = "Waiting for headset";
            SetPairing(false);
            if (resumePairing && server != null) {
                resumePairing = false;
                try { server.StandardInput.WriteLine("P"); server.StandardInput.Flush(); }
                catch (IOException ex) { Append(ex.Message); }
            }
        } else if (line == "App launcher ready") {
            launcherReady = true;
            UpdateButtons();
        } else if (line == "Close the running application before launching another.") {
            status.Text = line;
        } else if (code.Success) {
            pin.Text = "Pairing PIN   " + code.Groups[1].Value;
            SetPairing(true);
        } else if (line == "Pairing disabled") {
            SetPairing(false);
        } else if (line == "Client connected" || line == "Headset connected") {
            listening = false;
            SetPairing(false);
            status.Text = "Headset connected";
        } else if (line.StartsWith("Headset: ")) {
            status.Text = "Connected to " + line.Substring(9);
        } else if (line.StartsWith("Headset disconnected")) {
            launcherReady = false; UpdateButtons();
            status.Text = "Waiting for headset to reconnect";
        } else if (line.StartsWith("Client connection failed:") || line.StartsWith("Cannot listen on ") ||
                   line.StartsWith("Failed to start application:") || line == "Incorrect PIN" ||
                   line.Contains("ERROR [create_session]") || line.StartsWith("Server error:")) {
            if (error == null) error = line.Trim();
            status.Text = "Server reported an error";
            ShowConsole(true);
        }
    }

    void StartServer()
    {
        if (server != null || closing) return;
        status.Text = "Starting server…";
        address.Text = "";
        stopping = listening = false;
        SetPairing(false);
        error = null;
        string args = "--single-session --dashboard-control";
        if (File.Exists(Path.Combine(folder, "quest-lan.json")))
            args += " -f \"quest-lan.json\"";
        string app = appKeys[apps.SelectedIndex];
        if (app != "config") args += " --startup-app " + app;
        Append("App on connect: " + apps.Text);
        var child = new Process { StartInfo = new ProcessStartInfo(Path.Combine(folder, "wivrn-server.exe"), args) {
            WorkingDirectory = folder, UseShellExecute = false, CreateNoWindow = true,
            RedirectStandardInput = true, RedirectStandardOutput = true, RedirectStandardError = true,
            StandardOutputEncoding = Encoding.UTF8, StandardErrorEncoding = Encoding.UTF8
        }};
        Append(DateTime.Now.ToLongTimeString() + "  Starting WiVRn");
        string selected = encoderKeys[encoders.SelectedIndex];
        if (selected != "config") child.StartInfo.EnvironmentVariables["WIVRN_DASHBOARD_ENCODER"] = selected;
        else child.StartInfo.EnvironmentVariables.Remove("WIVRN_DASHBOARD_ENCODER");
        Append("Video encoder: " + encoders.Text);
        DataReceivedEventHandler onLine = delegate(object sender, DataReceivedEventArgs e) {
            if (e.Data != null) BeginInvoke((Action)delegate { if (server == child) Received(e.Data); });
        };
        child.OutputDataReceived += onLine;
        child.ErrorDataReceived += onLine;
        try { child.Start(); }
        catch (Exception ex) {
            child.Dispose();
            status.Text = "Could not start server";
            Append(ex.Message);
            ShowConsole(true);
            return;
        }
        server = child;
        encoders.Enabled = false;
        run.Text = "Stop server";
        run.Enabled = true;
        child.BeginOutputReadLine();
        child.BeginErrorReadLine();
        Task.Run(delegate {
            child.WaitForExit(); // also drains both redirected streams
            BeginInvoke((Action)delegate { Ended(child); });
        });
    }

    void StopServer()
    {
        if (stopping || server == null) return;
        stopping = true;
        launcherReady = false; UpdateButtons();
        run.Enabled = false;
        SetPairing(false);
        status.Text = "Stopping server…";
        var child = server;
        child.StandardInput.Close();
        var timeout = new Timer { Interval = 6000 };
        timeout.Tick += delegate {
            timeout.Dispose();
            if (server != child || child.HasExited) return;
            try { child.Kill(); } catch (InvalidOperationException) { }
        };
        timeout.Start();
    }

    void Ended(Process child)
    {
        int result = child.ExitCode;
        child.Dispose();
        server = null;
        launcherReady = false; UpdateButtons();
        listening = false;
        SetPairing(false);
        Append("Server exited (" + result + ")");
        run.Text = "Start server";
        run.Enabled = true;
        if (closing) { Close(); return; }
        encoders.Enabled = true;
        if (restart) { restart = false; StartServer(); return; }
        if (!stopping && result == 0 && error == null) { StartServer(); return; }
        if (!stopping && (result != 0 || error != null)) {
            status.Text = "Session ended with an error";
            ShowConsole(true);
        } else status.Text = "Stopped";
    }

    [STAThread]
    static void Main()
    {
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        Application.Run(new Dashboard());
    }
}
