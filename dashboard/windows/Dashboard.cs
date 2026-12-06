// SPDX-License-Identifier: GPL-3.0-or-later
using System;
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
        Font = SystemFonts.MessageBoxFont;
        StartPosition = FormStartPosition.CenterScreen;
        MinimumSize = new Size(450, 225);
        Size = new Size(650, 225);
        var layout = new TableLayoutPanel { Dock = DockStyle.Fill, Padding = new Padding(16), ColumnCount = 1, RowCount = 5 };
        for (int i = 0; i < 4; i++) layout.RowStyles.Add(new RowStyle(SizeType.AutoSize));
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
        layout.Controls.Add(console, 0, 4);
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
        Shown += delegate { StartServer(); };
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
        if (File.Exists(Path.Combine(folder, "quest-lan.json"))) {
            args += " -f \"quest-lan.json\"";
            if (File.Exists(Path.Combine(folder, "hello_xr.exe")))
                args += " -- \"" + Path.Combine(folder, "hello_xr.exe") + "\" -g D3D11";
        }
        var child = new Process { StartInfo = new ProcessStartInfo(Path.Combine(folder, "wivrn-server.exe"), args) {
            WorkingDirectory = folder, UseShellExecute = false, CreateNoWindow = true,
            RedirectStandardInput = true, RedirectStandardOutput = true, RedirectStandardError = true,
            StandardOutputEncoding = Encoding.UTF8, StandardErrorEncoding = Encoding.UTF8
        }};
        Append(DateTime.Now.ToLongTimeString() + "  Starting WiVRn");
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
