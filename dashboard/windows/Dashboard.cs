// SPDX-License-Identifier: GPL-3.0-or-later
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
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
    readonly Button browse = new Button { Text = "Browse…", AutoSize = true };
    readonly string appPreference = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "WiVRn", "dashboard-app.txt");
    string customExe = "", customArgs = "";
    readonly string preference = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "WiVRn", "dashboard-encoder.txt");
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
    int expandedHeight = 480;

    Dashboard()
    {
        Text = "WiVRn Server";
        Icon = Icon.ExtractAssociatedIcon(Application.ExecutablePath);
        Font = SystemFonts.MessageBoxFont;
        StartPosition = FormStartPosition.CenterScreen;
        MinimumSize = new Size(510, 300);
        Size = new Size(650, 300);
        var layout = new TableLayoutPanel { Dock = DockStyle.Fill, Padding = new Padding(16), ColumnCount = 1, RowCount = 6 };
        for (int i = 0; i < 5; i++) layout.RowStyles.Add(new RowStyle(SizeType.AutoSize));
        layout.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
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
        options.Controls.Add(browse, 2, 1);
        browse.Click += delegate { ChooseExecutable(); };
        apps.SelectionChangeCommitted += delegate { SaveApp(); };
        apps.Enabled = browse.Enabled = false;
        layout.Controls.Add(options, 0, 4);
        layout.Controls.Add(console, 0, 5);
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
            string[] installed = new string[0];
            try { installed = await Task.Run(() => ReadServerList("--list-applications")); }
            catch (Exception ex) { if (!IsDisposed) Append("Application discovery: " + ex.Message); }
            if (IsDisposed || closing) return;
            LoadApps(installed);
            apps.Enabled = browse.Enabled = true;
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
        if (!show) expandedHeight = Height;
        expanded = console.Visible = show;
        Height = show ? Math.Max(expandedHeight, 400) : MinimumSize.Height;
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

    void LoadApps(string[] installed)
    {
        AddApp("none", "Choose in headset");
        var titles = new List<KeyValuePair<string, string>>();
        foreach (string line in installed) {
            var fields = line.TrimEnd('\r').Split('\t');
            if (fields.Length == 2 && Regex.IsMatch(fields[0], @"\A(?:[0-9]+|vr\.[A-Za-z0-9._-]+)\z"))
                titles.Add(new KeyValuePair<string, string>(fields[0], fields[1]));
        }
        titles.Sort((left, right) => StringComparer.CurrentCultureIgnoreCase.Compare(left.Value, right.Value));
        foreach (var app in titles) AddApp(app.Key, app.Value);
        if (File.Exists(Path.Combine(folder, "hello_xr.exe"))) AddApp("hello", "HelloXR (test)");
        AddApp("config", "Server configuration");
        string key = File.Exists(Path.Combine(folder, "quest-lan.json")) ? "none" : "config";
        try {
            if (File.Exists(appPreference)) {
                var saved = File.ReadAllLines(appPreference);
                if (saved.Length > 0) key = saved[0];
                if (saved.Length >= 3 && File.Exists(saved[1])) {
                    customExe = saved[1];
                    customArgs = saved[2];
                    AddApp("custom", Path.GetFileName(customExe));
                }
            }
        } catch (IOException ex) { Append(ex.Message); }
        apps.SelectedIndex = Math.Max(0, appKeys.IndexOf(key));
    }

    void SaveApp()
    {
        try {
            Directory.CreateDirectory(Path.GetDirectoryName(appPreference));
            File.WriteAllLines(appPreference, new[] { appKeys[apps.SelectedIndex], customExe, customArgs });
        } catch (Exception ex) { Append(ex.Message); }
        Append("App on next connection: " + apps.Text);
        RestartListener();
    }

    void ChooseExecutable()
    {
        using (var picker = new OpenFileDialog { Filter = "Windows applications (*.exe)|*.exe", Title = "Select an OpenXR application" }) {
            if (picker.ShowDialog(this) != DialogResult.OK) return;
            using (var dialog = new Form { Text = Path.GetFileName(picker.FileName), ClientSize = new Size(430, 104),
                    StartPosition = FormStartPosition.CenterParent, FormBorderStyle = FormBorderStyle.FixedDialog, MinimizeBox = false, MaximizeBox = false }) {
                var args = new TextBox { Left = 12, Top = 30, Width = 406, Text = customExe == picker.FileName ? customArgs : "" };
                var ok = new Button { Text = "Select", Left = 258, Top = 66, DialogResult = DialogResult.OK };
                var cancel = new Button { Text = "Cancel", Left = 342, Top = 66, DialogResult = DialogResult.Cancel };
                dialog.Controls.AddRange(new Control[] { new Label { Text = "Launch arguments (optional)", AutoSize = true, Left = 12, Top = 8 }, args, ok, cancel });
                dialog.AcceptButton = ok;
                dialog.CancelButton = cancel;
                if (dialog.ShowDialog(this) != DialogResult.OK) return;
                customExe = picker.FileName;
                customArgs = args.Text;
            }
        }
        int index = appKeys.IndexOf("custom");
        if (index < 0) { index = appKeys.Count; AddApp("custom", Path.GetFileName(customExe)); }
        else apps.Items[index] = Path.GetFileName(customExe);
        apps.SelectedIndex = index;
        SaveApp();
    }

    string[] ReadServerList(string option)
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
            return output.GetAwaiter().GetResult().Split('\n');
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
        if (app == "hello") args += " -- \"" + Path.Combine(folder, "hello_xr.exe") + "\" -g D3D11";
        else if (app == "custom") args += " -- \"" + customExe + "\" " + customArgs;
        else if (app != "config") args += " --startup-app " + app;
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
