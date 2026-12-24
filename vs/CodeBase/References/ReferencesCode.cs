using System;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Documents;
using System.Windows.Media;

namespace CodeBase
{
    /// <summary>
    /// A line of code with the name on a coloured ground: read bluish, written reddish, as in the other extension. The
    /// colours are half transparent, so they fit every theme and a selected line, too.
    /// </summary>
    internal sealed class ReferencesCode : TextBlock
    {
        /// <summary>A name further to the right would often be behind the end of the column.</summary>
        private const int MostInFront = 100, KeptInFront = 60;

        public static readonly Brush ReadBrush = Ground(0x59, 0x00, 0xA8, 0xD0);
        public static readonly Brush WriteBrush = Ground(0x73, 0xF0, 0x50, 0x46);
        public static readonly Brush DeclarationBrush = Ground(0x59, 0x80, 0x80, 0x80);

        public static readonly DependencyProperty PlaceProperty = DependencyProperty.Register(
            nameof(Place), typeof(ReferencePlace), typeof(ReferencesCode), new PropertyMetadata(null, (d, e) => ((ReferencesCode)d).Show()));

        public ReferencePlace Place
        {
            get => (ReferencePlace)GetValue(PlaceProperty);
            set => SetValue(PlaceProperty, value);
        }

        private static Brush Ground(byte a, byte r, byte g, byte b)
        {
            var brush = new SolidColorBrush(Color.FromArgb(a, r, g, b));
            brush.Freeze();
            return brush;
        }

        private void Show()
        {
            Inlines.Clear();
            ReferencePlace place = Place;
            if (place == null)
            {
                return;
            }
            string code = place.Code;
            if (code == null || place.NameStart < 0)
            {
                Inlines.Add(new Run(code ?? "строка не читается"));
                return;
            }
            int from = place.NameStart > MostInFront ? place.NameStart - KeptInFront : 0, end = place.NameStart + place.Length;
            Inlines.Add(new Run((from > 0 ? "…" : "") + Clean(code.Substring(from, place.NameStart - from))));
            Inlines.Add(new Run(code.Substring(place.NameStart, place.Length))
            {
                Background = place.Certainty == Certainty.Declaration || place.Certainty == Certainty.Unresolved ? DeclarationBrush : place.IsWrite ? WriteBrush : ReadBrush,
            });
            Inlines.Add(new Run(Clean(code.Substring(end))));
        }

        /// <summary>Tabs in the middle of a line would move everything behind them.</summary>
        private static string Clean(string code) => code.Replace('\t', ' ');
    }
}
