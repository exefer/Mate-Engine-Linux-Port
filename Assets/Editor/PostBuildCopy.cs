using UnityEditor;
using UnityEditor.Callbacks;
using System.IO;
using UnityEngine;

public abstract class PostBuildCopy
{
    [PostProcessBuild]
    public static void OnPostprocessBuild(BuildTarget target, string pathToBuiltProject)
    {
        string buildDir = Path.GetDirectoryName(pathToBuiltProject);

        string launcherScript = Path.Combine(Directory.GetCurrentDirectory(), "launch.sh");
        string installerScript = Path.Combine(Directory.GetCurrentDirectory(), "install.sh");
        
        if (buildDir != null)
        {
            string scriptDestination = Path.Combine(buildDir, "launch.sh");
            
            if (File.Exists(launcherScript))
            {
                File.Copy(launcherScript, scriptDestination, true);
                Debug.Log("Copied launch.sh to build folder.");
            }
            else
            {
                Debug.LogError("Looks like you forgot to put a extra but important script to launch the game!");
            }
            
            BuildLayerShellLibrary(buildDir);

            scriptDestination = Path.GetFullPath(Path.Combine(buildDir, "..", "install.sh"));
            
            if (!File.Exists(installerScript))
            {
                Debug.LogError("Looks like you forgot to put a extra but important script to install the game!");
            }
            else if (Path.GetFullPath(installerScript) == scriptDestination)
            {
                Debug.Log("install.sh already sits at the distribution root; nothing to copy.");
            }
            else
            {
                File.Copy(installerScript, scriptDestination, true);
                Debug.Log("Copied install.sh outside the build folder.");
            }
        }
    }

    // Optional: without it the build still runs, just without layer-shell mode.
    private static void BuildLayerShellLibrary(string buildDir)
    {
        string source = Path.Combine(Directory.GetCurrentDirectory(), "Plugins", "WaylandLayerShell");
        try
        {
            using var make = System.Diagnostics.Process.Start("make", $"-C \"{source}\"");
            make.WaitForExit();
            if (make.ExitCode == 0)
            {
                File.Copy(Path.Combine(source, "libmatelayer.so"), Path.Combine(buildDir, "libmatelayer.so"), true);
                File.Copy(Path.Combine(source, "libmateswapchain.so"), Path.Combine(buildDir, "libmateswapchain.so"), true);
                return;
            }
        }
        catch (System.Exception e)
        {
            Debug.LogWarning(e.Message);
        }
        Debug.LogWarning("libmatelayer.so was not built; Wayland layer-shell mode will be unavailable.");
    }
}
