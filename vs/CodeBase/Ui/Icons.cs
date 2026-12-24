using System;
using System.IO;
using Microsoft.VisualStudio.Imaging;
using Microsoft.VisualStudio.Imaging.Interop;

namespace CodeBase
{
    /// <summary>The pictures of Visual Studio for the kinds of the server.</summary>
    internal static class Icons
    {
        public static ImageMoniker OfKind(string kind)
        {
            switch (kind)
            {
            case "namespace": return KnownMonikers.Namespace;
            case "class": return KnownMonikers.Class;
            case "struct": return KnownMonikers.Structure;
            case "union": return KnownMonikers.Union;
            case "interface": return KnownMonikers.Interface;
            case "enum": return KnownMonikers.Enumeration;
            case "enum_member": return KnownMonikers.EnumerationItemPublic;
            case "function":
            case "method":
            case "test": return KnownMonikers.Method;
            case "field": return KnownMonikers.Field;
            case "property": return KnownMonikers.Property;
            case "variable": return KnownMonikers.LocalVariable;
            case "alias": return KnownMonikers.TypeDefinition;
            case "delegate": return KnownMonikers.Delegate;
            case "macro": return KnownMonikers.MacroPublic;
            default: return KnownMonikers.Document;
            }
        }

        public static bool IsMethod(string kind) => kind == "method";
        public static bool IsClass(string kind) => kind == "class" || kind == "struct";
        public static bool IsValue(string kind) => kind == "field" || kind == "variable" || kind == "property";
        public static bool IsFunction(string kind) => kind == "method" || kind == "function" || kind == "test";

        public static ImageMoniker OfFile(string path)
        {
            switch (Path.GetExtension(path).ToLowerInvariant())
            {
            case ".h":
            case ".hh":
            case ".hpp":
            case ".hxx":
            case ".inl": return KnownMonikers.CPPHeaderFile;
            case ".c":
            case ".cc":
            case ".cpp":
            case ".cxx": return KnownMonikers.CPPSourceFile;
            case ".cs": return KnownMonikers.CSSourceFile;
            default: return KnownMonikers.Document;
            }
        }
    }
}
