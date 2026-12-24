using System;

namespace CodeBase
{
    /// <summary>The numbers of CodeBase.vsct.</summary>
    internal static class Ids
    {
        public const string Package = "f6a1c0de-5b1e-4c7a-9d39-2c1f5a3e7b01";
        public const string OptionsPage = "f6a1c0de-5b1e-4c7a-9d39-2c1f5a3e7b04";
        public const string GlobalKeysText = "f6a1c0de-5b1e-4c7a-9d39-2c1f5a3e7b06";
        public const string EditorKeysText = "f6a1c0de-5b1e-4c7a-9d39-2c1f5a3e7b07";
        public const string ReferencesWindow = "f6a1c0de-5b1e-4c7a-9d39-2c1f5a3e7b20";

        /// <summary>The context in which the commands are visible; see OtherAssistant.</summary>
        public static readonly Guid Active = new Guid("f6a1c0de-5b1e-4c7a-9d39-2c1f5a3e7b02");
        public static readonly Guid Commands = new Guid("f6a1c0de-5b1e-4c7a-9d39-2c1f5a3e7b03");
        public static readonly Guid LogPane = new Guid("f6a1c0de-5b1e-4c7a-9d39-2c1f5a3e7b05");

        /// <summary>The scopes of the keys, see Keys.</summary>
        public static readonly Guid GlobalKeys = new Guid(GlobalKeysText);
        public static readonly Guid EditorKeys = new Guid(EditorKeysText);

        public const int FindSymbolDialog = 0x0100;
        public const int OpenFileInSolutionDialog = 0x0101;
        public const int FindReferences = 0x0102;
        public const int ListMethodsInCurrentFile = 0x0103;
        public const int GotoImplementation = 0x0104;
        public const int GotoRelated = 0x0105;
        public const int OpenCorrespondingFile = 0x0106;
        public const int NavigateBack = 0x0107;
        public const int NavigateForward = 0x0108;
        public const int RebuildIndex = 0x0109;
        public const int ShowLog = 0x010a;
        public const int ShowOptions = 0x010b;
        public const int ShowReferences = 0x0120;
        public const int CopyAnswer = 0x0121;
        public const int ReportAnswer = 0x0122;
    }
}
