// SPDX-License-Identifier: GPL-3.0-or-later
using System;
using System.Collections.Generic;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.IO;
using System.Text;
using System.Web.Script.Serialization;
using System.Windows.Forms;

internal sealed class LauncherApp
{
    public string id { get; set; }
    public string name { get; set; }
    public string exec { get; set; }
    public string arguments { get; set; }
    public string icon { get; set; }
}

internal static class AppLibrary
{
    internal static readonly string SettingsDirectory = Path.Combine(Environment.GetEnvironmentVariable("LOCALAPPDATA")
        ?? Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "WiVRn");
    static readonly string directory = Path.Combine(SettingsDirectory, "apps");

    internal static List<LauncherApp> Parse(string json)
    {
        return new JavaScriptSerializer().Deserialize<List<LauncherApp>>(json);
    }

    internal static void Save(LauncherApp app, LauncherApp previous)
    {
        Directory.CreateDirectory(directory);
        string file = Path.Combine(directory, app.id + ".json");
        var serializer = new JavaScriptSerializer();
        var fields = File.Exists(file)
            ? serializer.Deserialize<Dictionary<string, string>>(File.ReadAllText(file))
            : new Dictionary<string, string>();
        if (previous == null || previous.name != app.name) fields["name"] = app.name;
        if (previous == null || !String.Equals(previous.exec, app.exec, StringComparison.OrdinalIgnoreCase)) fields["exec"] = app.exec;
        fields["arguments"] = app.arguments;
        string temp = Path.Combine(directory, Guid.NewGuid().ToString("N") + ".tmp");
        try {
            File.WriteAllText(temp, serializer.Serialize(fields), new UTF8Encoding(false));
            if (File.Exists(file)) File.Replace(temp, file, null);
            else File.Move(temp, file);
        } finally { if (File.Exists(temp)) File.Delete(temp); }
    }

    internal static Bitmap Thumbnail(LauncherApp app)
    {
        var thumb = new Bitmap(32, 32);
        using (var g = Graphics.FromImage(thumb)) {
            g.InterpolationMode = InterpolationMode.HighQualityBicubic;
            try {
                if (!String.IsNullOrEmpty(app.icon) && File.Exists(app.icon) && !app.icon.EndsWith(".exe", StringComparison.OrdinalIgnoreCase)) {
                    using (var img = Image.FromFile(app.icon)) {
                        double scale = 32.0 / Math.Max(img.Width, img.Height);
                        int w = Math.Max(1, (int)(scale * img.Width)), h = Math.Max(1, (int)(scale * img.Height));
                        g.DrawImage(img, (32-w)/2, (32-h)/2, w, h);
                        return thumb;
                    }
                }
                string exe = File.Exists(app.icon) ? app.icon : app.exec;
                if (File.Exists(exe)) {
                    using (var icon = Icon.ExtractAssociatedIcon(exe))
                        if (icon != null) { g.DrawIcon(icon, new Rectangle(0, 0, 32, 32)); return thumb; }
                }
            } catch (Exception) { /* Missing or unsupported artwork uses the Windows application icon. */ }
            g.DrawIcon(SystemIcons.Application, new Rectangle(0, 0, 32, 32));
        }
        return thumb;
    }

    internal static LauncherApp Edit(IWin32Window owner, LauncherApp app)
    {
        using (var dialog = new Form { Text = app == null ? "Add application" : "Edit application",
            ClientSize = new Size(540, 174), StartPosition = FormStartPosition.CenterParent,
            FormBorderStyle = FormBorderStyle.FixedDialog, MinimizeBox = false, MaximizeBox = false }) {
            var name = new TextBox { Left = 114, Top = 12, Width = 410, Text = app == null ? "" : app.name };
            var path = new TextBox { Left = 114, Top = 47, Width = 326, Text = app == null ? "" : app.exec };
            var args = new TextBox { Left = 114, Top = 82, Width = 410, Text = app == null ? "" : app.arguments };
            var browse = new Button { Text = "Browse…", Left = 446, Top = 45 };
            var ok = new Button { Text = "Save", Left = 366, Top = 130 };
            var cancel = new Button { Text = "Cancel", Left = 450, Top = 130, DialogResult = DialogResult.Cancel };
            browse.Click += delegate {
                using (var file = new OpenFileDialog { Filter = "Windows applications (*.exe)|*.exe" }) {
                    if (File.Exists(path.Text)) file.FileName = path.Text;
                    if (file.ShowDialog(dialog) != DialogResult.OK) return;
                    path.Text = file.FileName;
                    if (String.IsNullOrWhiteSpace(name.Text)) name.Text = Path.GetFileNameWithoutExtension(file.FileName);
                }
            };
            ok.Click += delegate {
                string exe = path.Text.Trim().Trim('"');
                bool steam = app != null && app.exec == exe && exe.StartsWith("steam://launch/", StringComparison.Ordinal);
                if (String.IsNullOrWhiteSpace(name.Text) || (!steam && (!Path.IsPathRooted(exe) ||
                    !exe.EndsWith(".exe", StringComparison.OrdinalIgnoreCase) || !File.Exists(exe)))) {
                    MessageBox.Show(dialog, "Enter a name and select an existing executable.", dialog.Text);
                    return;
                }
                path.Text = steam ? exe : Path.GetFullPath(exe);
                dialog.DialogResult = DialogResult.OK;
            };
            dialog.Controls.AddRange(new Control[] {
                new Label { Left = 12, Top = 15, AutoSize = true, Text = "Name" }, name,
                new Label { Left = 12, Top = 50, AutoSize = true, Text = "Launch path" }, path, browse,
                new Label { Left = 12, Top = 85, AutoSize = true, Text = "Launch arguments" }, args, ok, cancel });
            dialog.AcceptButton = ok; dialog.CancelButton = cancel;
            if (dialog.ShowDialog(owner) != DialogResult.OK) return null;
            bool keepIcon = app != null && !String.IsNullOrEmpty(app.icon) &&
                (app.exec == path.Text || !app.icon.EndsWith(".exe", StringComparison.OrdinalIgnoreCase));
            return new LauncherApp { id = app == null ? "custom." + Guid.NewGuid().ToString("N") : app.id,
                name = name.Text.Trim(), exec = path.Text, arguments = args.Text, icon = keepIcon ? app.icon : path.Text };
        }
    }
}
