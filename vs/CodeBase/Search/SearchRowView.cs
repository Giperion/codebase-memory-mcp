using System;
using System.Collections.Generic;
using System.Globalization;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Documents;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using Microsoft.VisualStudio.Imaging.Interop;
using Microsoft.VisualStudio.PlatformUI;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Shell.Interop;

namespace CodeBase
{
    /// <summary>The widths of the columns, those of the header. The rows draw themselves again when they change.</summary>
    internal sealed class SearchColumns
    {
        public event Action Changed;

        public double[] Widths { get; private set; } = new double[0];

        public void Set(double[] widths)
        {
            bool same = widths.Length == Widths.Length;
            for (int i = 0; same && i < widths.Length; i++)
            {
                same = Math.Abs(widths[i] - Widths[i]) < 0.1;
            }
            if (!same)
            {
                Widths = widths;
                Changed?.Invoke();
            }
        }
    }

    /// <summary>
    /// Draws one row: icon and columns, with the letters that fit in bold. One element instead of a dozen for each row: the
    /// list is made anew with every key.
    /// </summary>
    internal sealed class SearchRowView : FrameworkElement
    {
        private const double IconSize = 16, IconSpace = 22, Gap = 10, Space = 3;

        public static readonly DependencyProperty ItemProperty = Register(nameof(Item), typeof(SearchItem));
        public static readonly DependencyProperty PaleBrushProperty = Register(nameof(PaleBrush), typeof(Brush));
        public static readonly DependencyProperty MarkBrushProperty = Register(nameof(MarkBrush), typeof(Brush));
        public static readonly DependencyProperty ColumnsProperty = DependencyProperty.Register(
            nameof(Columns), typeof(SearchColumns), typeof(SearchRowView),
            new FrameworkPropertyMetadata(null, FrameworkPropertyMetadataOptions.AffectsRender,
                                          (d, e) => ((SearchRowView)d).Follow((SearchColumns)e.OldValue, (SearchColumns)e.NewValue)));

        private SearchColumns followed;

        static SearchRowView()
        {
            TextElement.ForegroundProperty.OverrideMetadata(
                typeof(SearchRowView),
                new FrameworkPropertyMetadata(Brushes.Black, FrameworkPropertyMetadataOptions.Inherits | FrameworkPropertyMetadataOptions.AffectsRender));
        }

        public SearchRowView()
        {
            Loaded += (s, e) => Follow(followed, Columns);
            Unloaded += (s, e) => Follow(followed, null);
        }

        public SearchItem Item
        {
            get => (SearchItem)GetValue(ItemProperty);
            set => SetValue(ItemProperty, value);
        }

        public Brush PaleBrush
        {
            get => (Brush)GetValue(PaleBrushProperty);
            set => SetValue(PaleBrushProperty, value);
        }

        public Brush MarkBrush
        {
            get => (Brush)GetValue(MarkBrushProperty);
            set => SetValue(MarkBrushProperty, value);
        }

        public SearchColumns Columns
        {
            get => (SearchColumns)GetValue(ColumnsProperty);
            set => SetValue(ColumnsProperty, value);
        }

        protected override Size MeasureOverride(Size available)
        {
            double text = Math.Ceiling(TextElement.GetFontSize(this) * TextElement.GetFontFamily(this).LineSpacing);
            return new Size(double.IsInfinity(available.Width) ? 0 : available.Width, Math.Max(IconSize, text) + Space);
        }

        protected override void OnDpiChanged(DpiScale oldDpi, DpiScale newDpi)
        {
            base.OnDpiChanged(oldDpi, newDpi);
            InvalidateVisual();
        }

        protected override void OnRender(DrawingContext drawing)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            SearchItem item = Item;
            double[] widths = Columns?.Widths;
            if (item == null || widths == null)
            {
                return;
            }
            // Something to hit for the mouse, also between the letters.
            drawing.DrawRectangle(Brushes.Transparent, null, new Rect(RenderSize));
            DpiScale dpi = VisualTreeHelper.GetDpi(this);
            ImageSource icon = SearchIcons.Get(item.Icon, ImageThemingUtilities.GetImageBackgroundColor(this), (int)dpi.PixelsPerInchX);
            if (icon != null)
            {
                double top = Math.Round((ActualHeight - IconSize) / 2 * dpi.DpiScaleY) / dpi.DpiScaleY;
                drawing.DrawImage(icon, new Rect(0, top, IconSize, IconSize));
            }
            double left = 0;
            for (int i = 0; i < item.Cells.Length && i < widths.Length; i++)
            {
                double indent = i == 0 ? IconSpace : 0;
                double width = Math.Min(left + widths[i], ActualWidth) - left - indent - (i + 1 < widths.Length ? Gap : 0);
                if (width > 4 && item.Cells[i].Text.Length > 0)
                {
                    FormattedText text = Format(item.Cells[i], width, dpi.PixelsPerDip);
                    drawing.DrawText(text, new Point(left + indent, (ActualHeight - text.Height) / 2));
                }
                left += widths[i];
            }
        }

        private FormattedText Format(SearchCell cell, double width, double pixelsPerDip)
        {
            Brush plain = TextElement.GetForeground(this);
            var face = new Typeface(TextElement.GetFontFamily(this), FontStyles.Normal, FontWeights.Normal, FontStretches.Normal);
            var text = new FormattedText(cell.Text, CultureInfo.CurrentUICulture, FlowDirection.LeftToRight, face,
                                         TextElement.GetFontSize(this), plain, null, TextFormattingMode.Display, pixelsPerDip)
            {
                MaxTextWidth = width,
                MaxLineCount = 1,
                Trimming = TextTrimming.CharacterEllipsis
            };
            Brush pale = PaleBrush ?? plain, mark = MarkBrush ?? plain;
            if (cell.PaleBefore > 0)
            {
                text.SetForegroundBrush(pale, 0, cell.PaleBefore);
            }
            if (cell.PaleFrom < cell.Text.Length)
            {
                text.SetForegroundBrush(pale, cell.PaleFrom, cell.Text.Length - cell.PaleFrom);
            }
            for (int i = 0; i < cell.Marks.Length; i += 2)
            {
                text.SetFontWeight(FontWeights.Bold, cell.Marks[i], cell.Marks[i + 1]);
                text.SetForegroundBrush(mark, cell.Marks[i], cell.Marks[i + 1]);
            }
            return text;
        }

        /// <summary>Only while the row is in a window, or the columns would keep it alive.</summary>
        private void Follow(SearchColumns old, SearchColumns columns)
        {
            if (followed != null)
            {
                followed.Changed -= InvalidateVisual;
            }
            followed = columns;
            if (followed != null)
            {
                followed.Changed += InvalidateVisual;
            }
        }

        private static DependencyProperty Register(string name, Type type) =>
            DependencyProperty.Register(name, type, typeof(SearchRowView),
                                        new FrameworkPropertyMetadata(null, FrameworkPropertyMetadataOptions.AffectsRender));
    }

    /// <summary>The icons of Visual Studio as pictures, for each background and resolution once.</summary>
    internal static class SearchIcons
    {
        private static readonly Dictionary<Tuple<Guid, int, Color, int>, ImageSource> known =
            new Dictionary<Tuple<Guid, int, Color, int>, ImageSource>();

        public static ImageSource Get(ImageMoniker moniker, Color background, int dpi)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            var key = Tuple.Create(moniker.Guid, moniker.Id, background, dpi);
            if (known.TryGetValue(key, out ImageSource picture))
            {
                return picture;
            }
            var attributes = new ImageAttributes
            {
                StructSize = System.Runtime.InteropServices.Marshal.SizeOf(typeof(ImageAttributes)),
                ImageType = (uint)_UIImageType.IT_Bitmap,
                Format = (uint)_UIDataFormat.DF_WPF,
                LogicalWidth = 16,
                LogicalHeight = 16,
                Dpi = dpi,
                Background = (uint)(background.A << 24 | background.R << 16 | background.G << 8 | background.B),
                Flags = unchecked((uint)(_ImageAttributesFlags.IAF_RequiredFlags | _ImageAttributesFlags.IAF_Dpi
                                         | _ImageAttributesFlags.IAF_Background)),
            };
            var service = Package.GetGlobalService(typeof(SVsImageService)) as IVsImageService2;
            if (service?.GetImage(moniker, attributes) is IVsUIObject found && found.get_Data(out object data) == 0)
            {
                picture = data as BitmapSource;
                picture?.Freeze();
            }
            known[key] = picture;
            return picture;
        }
    }
}
