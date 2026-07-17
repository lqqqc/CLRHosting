using System;
using System.IO;
using System.Reflection;

public static class Loader
{
    public static int Run(string input)
    {
        try
        {
            string[] parts = input.Split(new[] { '|' }, 2);
            string assemblyPath = parts[0];
            string commandLine = parts.Length > 1 ? parts[1] : "";

            if (!File.Exists(assemblyPath))
            {
                Console.Error.WriteLine("Loader: target not found - " + assemblyPath);
                return -1;
            }

            string dir = Path.GetDirectoryName(Path.GetFullPath(assemblyPath));
            string oldDir = Directory.GetCurrentDirectory();
            Directory.SetCurrentDirectory(dir);

            AppDomain.CurrentDomain.AssemblyResolve += (s, e) =>
            {
                string name = new AssemblyName(e.Name).Name;
                string path = Path.Combine(dir, name + ".dll");
                return File.Exists(path) ? Assembly.LoadFrom(path) : null;
            };

            Assembly asm = Assembly.LoadFrom(assemblyPath);
            MethodInfo entryPoint = asm.EntryPoint;

            if (entryPoint == null)
            {
                Console.Error.WriteLine("Loader: no entry point found.");
                return -1;
            }

            ParameterInfo[] parameters = entryPoint.GetParameters();
            object[] args = null;

            if (parameters.Length == 1)
            {
                Type paramType = parameters[0].ParameterType;

                if (paramType == typeof(string))
                    args = new object[] { commandLine };
                else if (paramType == typeof(string[]))
                    args = new object[] { string.IsNullOrEmpty(commandLine)
                        ? new string[0]
                        : commandLine.Split(' ') };
            }

            object result = entryPoint.Invoke(null, args);

            if (result is int exitCode)
                return exitCode;

            return 0;
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine("Loader error: " + ex.ToString());
            return -1;
        }
    }
}
