#include "ui/geogebra_scheme.hpp"
#include "core/app_paths.hpp"
#include "ui/workspace_theme.hpp"

#include <QBuffer>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMimeDatabase>
#include <QWebEngineProfile>
#include <QWebEngineSettings>
#include <QWebEngineUrlRequestJob>
#include <QWebEngineUrlScheme>

namespace ui {
namespace {

QByteArray appletHtmlBytes() {
    QString html;
    html.reserve(36000);
    html.append(QStringLiteral(R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8" />
<meta name="viewport" content="width=device-width, initial-scale=1.0" />
<style id="lotus-theme">
  :root {
    --ggb-primary-color: %4;
    --ggb-primary-variant-color: %5;
    --ggb-dark-color: %4;
    --ggb-light-color: %6;
    --ggb-selection-color: rgba(182, 160, 245, 0.24);
    --ggb-button-border-radius: 5px;
    --lotus-canvas: %1;
    --lotus-sidebar: %7;
    --lotus-rail: %8;
    --lotus-raised: %5;
    --lotus-border: %9;
    --lotus-text: %2;
    --lotus-muted: %3;
    --lotus-accent: %4;
    --lotus-selection: %6;
  }
  html, body {
    margin: 0;
    padding: 0;
    width: 100%;
    height: 100%;
    overflow: hidden;
    background: var(--lotus-canvas);
    color: var(--lotus-text);
    font-family: sans-serif;
  }
  #ggb-container {
    width: 100%;
    height: 100%;
    background: var(--lotus-canvas);
  }
  #ggb-loading {
    position: absolute;
    inset: 0;
    display: flex;
    align-items: center;
    justify-content: center;
    font-size: 13px;
    color: var(--lotus-muted);
    background: var(--lotus-canvas);
    pointer-events: none;
    z-index: 20;
  }

  /* Override general.css base text & utility classes across all panels and menus */
  body .GeoGebraFrame label,
  body .GeoGebraFrame span,
  body .GeoGebraFrame td,
  body .GeoGebraFrame th,
  body .GeoGebraFrame .fg-neutral-900,
  body .GeoGebraFrame .fg-neutral-800,
  body .GeoGebraFrame .fg-neutral-0 {
    color: var(--lotus-text) !important;
  }
  body .GeoGebraFrame .fg-neutral-700,
  body .GeoGebraFrame .fg-neutral-600,
  body .GeoGebraFrame .fg-neutral-500 {
    color: var(--lotus-muted) !important;
  }
  body .GeoGebraFrame .neutral-0 {
    background-color: var(--lotus-canvas) !important;
  }
  body .GeoGebraFrame .neutral-100,
  body .GeoGebraFrame .neutral-200 {
    background-color: var(--lotus-sidebar) !important;
  }
  body .GeoGebraFrame .neutral-300 {
    background-color: var(--lotus-raised) !important;
  }
  body .GeoGebraFrame .floatingActionButton *,
  body .GeoGebraFrame .materialButton *,
  body .GeoGebraFrame .containedButton *,
  body .GeoGebraFrame .KeyboardSwitcher .gwt-Button.selected *,
  body .GeoGebraFrame .KeyBoard .selectedTab * {
    color: #15161a !important;
  }

  /* Lotus dark theme adaptation for GeoGebra HTML5 UI chrome */
  body .GeoGebraFrame,
  body .GeoGebraFrame .dockPanelParent,
  body .GeoGebraFrame .gwt-SplitLayoutPanel,
  body .GeoGebraFrame .euclidianView,
  body .GeoGebraFrame .EuclidianPanel {
    background-color: var(--lotus-canvas) !important;
    color: var(--lotus-text) !important;
    border-color: var(--lotus-border) !important;
  }
  body .GeoGebraFrame .toolbar,
  body .GeoGebraFrame .toolbar .header,
  body .GeoGebraFrame .toolbarPanel,
  body .GeoGebraFrame .algebraPanel,
  body .GeoGebraFrame .algebraView,
  body .GeoGebraFrame .perspectivePanel,
  body .GeoGebraFrame .TitleBarPanel,
  body .GeoGebraFrame .TitleBarPanelContent,
  body .GeoGebraFrame .StyleBarPanel,
  body .GeoGebraFrame .mowToolbar,
  body .GeoGebraFrame .keyboardPanel,
  body .GeoGebraFrame .KeyBoard {
    background-color: var(--lotus-sidebar) !important;
    color: var(--lotus-text) !important;
    border-color: var(--lotus-border) !important;
  }
  body .GeoGebraFrame .toolbar .toolbar_button,
  body .GeoGebraFrame .toolbar .header .flatButton,
  body .GeoGebraFrame .toolbar .header .iconButton,
  body .GeoGebraFrame .more,
  body .GeoGebraFrame .openResizeControlButton,
  body .GeoGebraFrame .resizeButton {
    background-color: var(--lotus-raised) !important;
    color: var(--lotus-text) !important;
    border-color: var(--lotus-border) !important;
  }
  body .GeoGebraFrame .toolbar .toolbar_button:hover,
  body .GeoGebraFrame .toolbar .header .flatButton:hover,
  body .GeoGebraFrame .toolbar .header .iconButton:hover,
  body .GeoGebraFrame .flatButton:hover,
  body .GeoGebraFrame .iconButton:hover {
    background-color: var(--lotus-selection) !important;
  }
  body .GeoGebraFrame .newRadioButtonTreeItemParent,
  body .GeoGebraFrame .gwt-Tree .gwt-TreeItem .elem,
  body .GeoGebraFrame .avInputItem,
  body .GeoGebraFrame .algebraViewObjectStylebar {
    background-color: var(--lotus-sidebar) !important;
    color: var(--lotus-text) !important;
    border-top-color: var(--lotus-border) !important;
    border-bottom-color: var(--lotus-border) !important;
  }
  body .GeoGebraFrame .avItem.avSelectedRow,
  body .GeoGebraFrame .avItem.avSelectedRow .marblePanel {
    background-color: var(--lotus-raised) !important;
  }
  body .GeoGebraFrame .marblePanel {
    border-right-color: var(--lotus-border) !important;
  }
  body .GeoGebraFrame .algebraPanel .elemText,
  body .GeoGebraFrame .algebraPanel .elemText *,
  body .GeoGebraFrame .algebraPanel .avPlainText,
  body .GeoGebraFrame .algebraPanel .avValue,
  body .GeoGebraFrame .algebraPanel .avValue *,
  body .GeoGebraFrame .algebraPanel .canvasVal,
  body .GeoGebraFrame .algebraPanel .scrollWrap {
    background-color: transparent !important;
    color: var(--lotus-text) !important;
  }
  body .GeoGebraFrame .avItem .avDefinition {
    background-color: transparent !important;
  }
  body .GeoGebraFrame .customScrollbar {
    scrollbar-color: var(--lotus-border) var(--lotus-sidebar) !important;
    color: var(--lotus-text) !important;
  }
  body .GeoGebraFrame .customScrollbar:hover {
    scrollbar-color: var(--lotus-muted) var(--lotus-sidebar) !important;
    color: var(--lotus-muted) !important;
  }
  body .GeoGebraFrame .customScrollbar > div {
    color: var(--lotus-text) !important;
  }
  body .GeoGebraFrame .avItem .elemText:not(.scrollableTextBox):after,
  body .GeoGebraFrame .avItem .elemText:not(.scrollableTextBox)::after {
    display: none !important;
    background: none !important;
  }
  body .GeoGebraFrame .avItem canvas,
  body .GeoGebraFrame .algebraView canvas,
  body .GeoGebraFrame .algebraPanel canvas {
    filter: invert(0.88) hue-rotate(180deg) !important;
  }
  body .GeoGebraFrame .newRadioButtonTreeItemParent.focused {
    background-color: var(--lotus-canvas) !important;
    border-top-color: var(--lotus-accent) !important;
    border-bottom-color: var(--lotus-accent) !important;
  }
)HTML"));
    html.append(QStringLiteral(R"HTML(  body .GeoGebraFrame .TabbedKeyBoard.KeyBoard {
    background-color: var(--lotus-rail) !important;
    border-top: 1px solid var(--lotus-border) !important;
    box-shadow: none !important;
  }
  body .GeoGebraFrame .TabbedKeyBoard .KeyBoardContentNumbers,
  body .GeoGebraFrame .TabbedKeyBoard .KeyBoardContentSpecialChars,
  body .GeoGebraFrame .TabbedKeyBoard .KeyBoardContentLetters,
  body .GeoGebraFrame .TabbedKeyBoard .KeyPanelRow {
    background: transparent !important;
  }
  body .GeoGebraFrame .KeyBoard,
  body .GeoGebraFrame .KeyBoard .gwt-Label,
  body .GeoGebraFrame .KeyBoard .gwt-HTML,
  body .GeoGebraFrame .KeyBoard .switchKeyboard,
  body .GeoGebraFrame .KeyBoard .KeyBoardButton,
  body .GeoGebraFrame .KeyBoard .KeyBoardButton div,
  body .GeoGebraFrame .KeyboardSwitcher .gwt-Button {
    color: var(--lotus-text) !important;
  }
  body .GeoGebraFrame .KeyboardSwitcher .gwt-Button:hover {
    color: var(--lotus-accent) !important;
    background: transparent !important;
  }
  body .GeoGebraFrame .KeyboardSwitcher .gwt-Button.selected,
  body .GeoGebraFrame .KeyBoard .switchKeyboard.selected,
  body .GeoGebraFrame .KeyBoard .selectedTab {
    background-color: var(--lotus-accent) !important;
    color: #15161a !important;
  }
  body .GeoGebraFrame .KeyBoard.TabbedKeyBoard .KeyBoardButton {
    background-color: var(--lotus-raised) !important;
    border: 1px solid var(--lotus-border) !important;
    box-shadow: none !important;
  }
  body .GeoGebraFrame .KeyBoard.TabbedKeyBoard .KeyBoardButton:hover {
    background-color: var(--lotus-selection) !important;
    border-color: var(--lotus-accent) !important;
  }
  body .GeoGebraFrame .KeyBoard.TabbedKeyBoard .KeyBoardButton.colored,
  body .GeoGebraFrame .KeyBoard.TabbedKeyBoard .KeyBoardButton.accentDown {
    background-color: var(--lotus-sidebar) !important;
  }
  body .GeoGebraFrame .avNameLogo,
  body .GeoGebraFrame .elemText,
  body .GeoGebraFrame .avDefinition,
  body .GeoGebraFrame .avDefinitionPlain,
  body .GeoGebraFrame .gwt-Label,
  body .GeoGebraFrame .gwt-HTML,
  body .GeoGebraFrame .mq-math-mode,
  body .GeoGebraFrame .mq-math-mode *,
  body .GeoGebraFrame input,
  body .GeoGebraFrame textarea,
  body .GeoGebraFrame select {
    color: var(--lotus-text) !important;
  }
  body .GeoGebraFrame input,
  body .GeoGebraFrame textarea,
  body .GeoGebraFrame select,
  body .GeoGebraFrame .AutoCompleteTextFieldW,
  body .GeoGebraFrame .TextField {
    background-color: var(--lotus-canvas) !important;
    border-color: var(--lotus-border) !important;
  }
  body .GeoGebraFrame .mq-editable-field .mq-cursor {
    border-color: var(--lotus-accent) !important;
  }
  body .GeoGebraFrame .gwt-SplitLayoutPanel-HDragger,
  body .GeoGebraFrame .gwt-SplitLayoutPanel-VDragger {
    background-color: var(--lotus-border) !important;
  }
  body .GeoGebraFrame .floatingActionButton,
  body .GeoGebraFrame .materialButton,
  body .GeoGebraFrame .containedButton {
    background-color: var(--lotus-accent) !important;
    color: #15161a !important;
  }
  body .gwt-PopupPanel,
  body .gwt-PopupPanel.contextSubMenu,
  body .gwt-PopupPanel.compactMenu,
  body .gwt-PopupPanel.helpPopupAV,
  body .gwt-PopupPanel.helpPopupAVBottom,
  body .gwt-PopupPanel.GeoGebraPopup,
  body .gwt-MenuBarPopup,
  body .gwt-SuggestBoxPopup,
  body .gwt-SuggestBoxPopup.ggb-AlgebraViewSuggestionPopup.matDesign,
  body .autoCompletePopup,
  body .submenuWithHeading,
  body .previewPointsPopup,
  body .appPickerPopup,
  body .quickStyleBarPopup,
  body .GeoGebraFrame .quickStyleBarPopup,
  body .GeoGebraFrame .quickStylebar,
  body .dropDownPopup,
  body .dropDownPopup.inlineComboBoxPopup,
  body .GeoGebraFrame .floatingSideSheet,
  body .GeoGebraFrame .PropertiesViewW,
  body .GeoGebraFrame .sideSheet,
  body .GeoGebraFrame .sideSheet .contentPanel,
  body .GeoGebraFrame .sideSheet .tabPanel,
  body .GeoGebraFrame .propertiesTab,
  body .GeoGebraFrame .floatingMenuView,
  body .GeoGebraFrame .headeredMenuView,
  body .GeoGebraFrame .subMenu,
  body .GeoGebraFrame .menuView,
  body .GeoGebraFrame .headerView,
  body .GeoGebraFrame .dialogComponent,
  body .GeoGebraFrame .contextMenu,
  body .GeoGebraFrame .dialogMainPanel,
  body .GeoGebraFrame .toolChooserPopup {
    background-color: var(--lotus-sidebar) !important;
    color: var(--lotus-text) !important;
    border-color: var(--lotus-border) !important;
  }
  body .gwt-PopupPanel,
  body .gwt-MenuBarPopup,
  body .gwt-SuggestBoxPopup,
  body .GeoGebraFrame .floatingSideSheet,
  body .GeoGebraFrame .floatingMenuView,
  body .GeoGebraFrame .dialogComponent,
  body .dropDownPopup {
    border: 1px solid var(--lotus-border) !important;
  }
  body .gwt-PopupPanel *:not(.colorPalette):not(.colorPalette *),
  body .GeoGebraFrame .gwt-PopupPanel *:not(.colorPalette):not(.colorPalette *),
  body .gwt-MenuBarPopup *,
  body .gwt-SuggestBoxPopup *,
  body .gwt-PopupPanel .listMenuItem,
  body .gwt-PopupPanel .listMenuItem .gwt-HTML,
  body .gwt-PopupPanel .listMenuItem .gwt-InlineLabel,
  body .gwt-PopupPanel .listMenuItem .html-face,
  body .gwt-PopupPanel .listMenuItem .text,
  body .gwt-PopupPanel .listMenuItem .itemWithButton,
  body .gwt-PopupPanel .gwt-MenuItem,
  body .gwt-PopupPanel .gwt-Label,
  body .gwt-PopupPanel .checkMarkMenuItem,
  body .gwt-SuggestBoxPopup .item,
  body .autocompleteSyntaxHeading,
  body .autocompleteSyntaxContent,
  body .autocompleteSyntaxContent *,
  body .helpPopupAV .inputHelp-leaf,
  body .helpPopupAVBottom .inputHelp-leaf,
  body .appPickerPopup .appPickerLabel {
    color: var(--lotus-text) !important;
    background-color: transparent !important;
  }
)HTML"));
    html.append(QStringLiteral(R"HTML(  body .gwt-PopupPanel .listMenuItem:hover,
  body .gwt-PopupPanel .listMenuItem.fakeFocus,
  body .gwt-PopupPanel.contextSubMenu .listMenuItem.ariaItemWithButton.selectedItem,
  body .gwt-PopupPanel.contextSubMenu .listMenuItem.selectedItem,
  body .gwt-PopupPanel .listMenuItem.selectedItem,
  body .gwt-PopupPanel .gwt-MenuItem-selected,
  body .gwt-PopupPanel .gwt-MenuItem:hover,
  body .gwt-PopupPanel.contextSubMenu .listMenuItem .itemWithButton .text:hover,
  body .gwt-PopupPanel.contextSubMenu .listMenuItem .itemWithButton .gwt-Image:hover,
  body .quickStyleBarPopup .checkMarkMenuItem:hover,
  body .GeoGebraFrame .quickStyleBarPopup.labelStyle .checkMarkMenuItem:hover,
  body .GeoGebraFrame .quickStyleBarPopup .lineThicknessItem:hover,
  body .gwt-SuggestBoxPopup .item:hover,
  body .gwt-SuggestBoxPopup .item.selectedItem,
  body .gwt-SuggestBoxPopup .selectedItem,
  body .helpPopupAV .inputHelp-leaf:hover,
  body .helpPopupAVBottom .inputHelp-leaf:hover,
  body .appPickerPopup .appPickerRow:hover {
    background-color: var(--lotus-selection) !important;
    color: var(--lotus-text) !important;
  }
  body .GeoGebraFrame .quickStylebar {
    background-color: var(--lotus-sidebar) !important;
    color: var(--lotus-text) !important;
    border: 1px solid var(--lotus-border) !important;
    box-shadow: 0 4px 16px rgba(0, 0, 0, 0.45) !important;
  }
  body .GeoGebraFrame .quickStylebar .IconButton,
  body .GeoGebraFrame .quickStylebar .iconButton,
  body .GeoGebraFrame .quickStylebar .flatButton,
  body .GeoGebraFrame .quickStylebar .btnBold,
  body .GeoGebraFrame .quickStylebar .btnItalic,
  body .GeoGebraFrame .quickStylebar .iconButton.fontButton {
    background-color: transparent !important;
    border-color: transparent !important;
    color: var(--lotus-text) !important;
  }
  body .GeoGebraFrame .quickStylebar .IconButton:hover,
  body .GeoGebraFrame .quickStylebar .iconButton:hover,
  body .GeoGebraFrame .quickStylebar .flatButton:hover,
  body .GeoGebraFrame .quickStylebar .btnBold:hover,
  body .GeoGebraFrame .quickStylebar .btnItalic:hover,
  body .GeoGebraFrame .quickStylebar .iconButton.fontButton:hover,
  body .GeoGebraFrame .quickStylebar .iconButton.fontButton.focus,
  body .GeoGebraFrame .quickStylebar .iconButton.fontButton.active,
  body .GeoGebraFrame .quickStylebar .btnBold.gwt-ToggleButton-down,
  body .GeoGebraFrame .quickStylebar .btnItalic.gwt-ToggleButton-down {
    background-color: var(--lotus-selection) !important;
    border-color: var(--lotus-accent) !important;
  }
  body .GeoGebraFrame .quickStylebar .iconButton.fontButton .textIcon,
  body .GeoGebraFrame .quickStylebar .buttonContent,
  body .GeoGebraFrame .quickStyleBarPopup .gwt-Label,
  body .GeoGebraFrame .quickStyleBarPopup .gwt-HTML,
  body .GeoGebraFrame .quickStyleBarPopup .checkMarkMenuItem,
  body .GeoGebraFrame .quickStyleBarPopup .lineThicknessItem.textItem .gwt-Label {
    color: var(--lotus-text) !important;
  }
  body .GeoGebraFrame .quickStylebar .divider,
  body .GeoGebraFrame .quickStylebar .separator,
  body .GeoGebraFrame .quickStyleBarPopup .divider {
    background-color: var(--lotus-border) !important;
    border-color: var(--lotus-border) !important;
  }
  body .GeoGebraFrame .quickStyleBarPopup .lineThicknessItem .linePreview {
    background-color: var(--lotus-text) !important;
  }
  body .gwt-PopupPanel .listMenuItem.gwt-MenuItem-disabled,
  body .gwt-PopupPanel .gwt-MenuItem-disabled {
    color: var(--lotus-muted) !important;
    opacity: 0.55 !important;
  }
  body .autocompleteSyntaxHeading,
  body .menuSeparator,
  body .GeoGebraFrame .menuView .divider {
    border-color: var(--lotus-border) !important;
    background-color: var(--lotus-border) !important;
  }
  body .autocompleteSyntaxHeading {
    background-color: var(--lotus-raised) !important;
  }
  body .gwt-PopupPanel .listMenuItem img,
  body .gwt-PopupPanel .listMenuItem svg,
  body .autocompleteSyntaxHeading img,
  body .appPickerPopup img,
  body .quickStyleBarPopup .buttonList img,
  body .GeoGebraFrame .quickStyleBarPopup .checkMarkMenuItem img,
  body .GeoGebraFrame .quickStyleBarPopup .lineThicknessItem .checkImg,
  body .GeoGebraFrame .quickStylebar .IconButton img,
  body .GeoGebraFrame .quickStylebar .IconButton svg,
  body .GeoGebraFrame .quickStylebar .btnBold img,
  body .GeoGebraFrame .quickStylebar .btnItalic img {
    filter: invert(0.86) hue-rotate(180deg) brightness(1.05);
  }
  body .GeoGebraFrame .headerView {
    border-bottom: 1px solid var(--lotus-border) !important;
    box-shadow: none !important;
  }
  body .GeoGebraFrame .headerView .titleHeader,
  body .GeoGebraFrame .headerView .titleHeader > div,
  body .GeoGebraFrame .headerView .headerCaption,
  body .GeoGebraFrame .sideSheet,
  body .GeoGebraFrame .sideSheet .tabPanel,
  body .GeoGebraFrame .sideSheet .checkboxPanel,
  body .GeoGebraFrame .sideSheet .checkboxPanel .checkboxLbl,
  body .GeoGebraFrame .checkboxPanel .checkboxLbl,
  body .GeoGebraFrame .sideSheet .radioButton,
  body .GeoGebraFrame .sideSheet .radioButton .gwt-Label,
  body .GeoGebraFrame .sideSheet .sliderComponent,
  body .GeoGebraFrame .sideSheet .sliderComponent .gwt-Label,
  body .GeoGebraFrame .sideSheet .gwt-Label,
  body .GeoGebraFrame .floatingSideSheet .gwt-Label,
  body .GeoGebraFrame .floatingSideSheet .gwt-HTML,
  body .GeoGebraFrame .floatingSideSheet .gwt-InlineLabel,
  body .GeoGebraFrame .menuView .menuItemView,
  body .GeoGebraFrame .menuView .groupLabel,
  body .GeoGebraFrame .expandableList .header .title,
  body .GeoGebraFrame .dialogComponent .gwt-Label,
  body .GeoGebraFrame .dialogComponent .gwt-CheckBox label {
    color: var(--lotus-text) !important;
  }
  body .GeoGebraFrame .checkboxPanel.disabled .checkboxLbl {
    color: var(--lotus-muted) !important;
  }
  body .GeoGebraFrame .componentTab .scrollPanel {
    background-color: var(--lotus-sidebar) !important;
    border-bottom: 1px solid var(--lotus-border) !important;
  }
  body .GeoGebraFrame .componentTab .left,
  body .GeoGebraFrame .componentTab .right {
    display: none !important;
  }
  body .GeoGebraFrame .componentTab .tabList .tabBtn {
    background-color: transparent !important;
    border-radius: 6px !important;
  }
  body .GeoGebraFrame .componentTab .tabList .tabBtn .gwt-Label {
    color: var(--lotus-muted) !important;
  }
  body .GeoGebraFrame .componentTab .tabList .tabBtn:hover {
    background-color: var(--lotus-raised) !important;
  }
  body .GeoGebraFrame .componentTab .tabList .tabBtn:hover .gwt-Label {
    color: var(--lotus-text) !important;
  }
  body .GeoGebraFrame .componentTab .tabList .tabBtn.selected {
    background-color: var(--lotus-selection) !important;
  }
  body .GeoGebraFrame .componentTab .tabList .tabBtn.selected .gwt-Label {
    color: var(--lotus-accent) !important;
  }
)HTML"));
    html.append(QStringLiteral(R"HTML(  body .GeoGebraFrame .dropDown,
  body .GeoGebraFrame .comboBox,
  body .GeoGebraFrame .inputTextField,
  body .GeoGebraFrame .textEdit {
    background-color: var(--lotus-canvas) !important;
    border-color: var(--lotus-border) !important;
    color: var(--lotus-text) !important;
  }
  body .GeoGebraFrame .dropDown:hover:not(.error),
  body .GeoGebraFrame .comboBox:hover:not(.error),
  body .GeoGebraFrame .inputTextField:hover:not(.error),
  body .GeoGebraFrame .textEdit:hover:not(.error) {
    border-color: var(--lotus-muted) !important;
  }
  body .GeoGebraFrame .dropDown.active:not(.error),
  body .GeoGebraFrame .comboBox.active:not(.error),
  body .GeoGebraFrame .inputTextField.active:not(.error),
  body .GeoGebraFrame .textEdit.active:not(.error),
  body .GeoGebraFrame .inputTextField.focusState:not(.error) {
    border-color: var(--lotus-accent) !important;
  }
  body .GeoGebraFrame .dropDown .optionLabelHolder .label,
  body .GeoGebraFrame .comboBox .optionLabelHolder .label,
  body .GeoGebraFrame .inputTextField .optionLabelHolder .label,
  body .GeoGebraFrame .textEdit .optionLabelHolder .label {
    background-color: var(--lotus-sidebar) !important;
    color: var(--lotus-muted) !important;
  }
  body .GeoGebraFrame .dropDown .optionLabelHolder .selectedOption,
  body .GeoGebraFrame .comboBox .optionLabelHolder .selectedOption,
  body .GeoGebraFrame .inputTextField .optionLabelHolder .selectedOption,
  body .GeoGebraFrame .textEdit .optionLabelHolder .selectedOption,
  body .GeoGebraFrame .inputTextField .TextField,
  body .GeoGebraFrame .dropDownPopup .dropDownElement {
    color: var(--lotus-text) !important;
    background-color: transparent !important;
  }
  body .GeoGebraFrame .dropDownPopup .dropDownElement:hover,
  body .GeoGebraFrame .dropDownPopup .selectedDropDownElement,
  body .GeoGebraFrame .dropDownPopup .selectedDropDownElement:hover,
  body .GeoGebraFrame .menuView .menuItemView:hover,
  body .GeoGebraFrame .tabPanel .buttonWithIcon:hover,
  body .GeoGebraFrame .expandableList .header:hover,
  body .GeoGebraFrame .quickStyleBarPopup .checkMarkMenuItem:hover {
    background-color: var(--lotus-selection) !important;
    color: var(--lotus-text) !important;
  }
  body .GeoGebraFrame .expandableList.extended,
  body .GeoGebraFrame .headerDivider,
  body .GeoGebraFrame .statistics .sideSheet .contentPanel .group,
  body .GeoGebraFrame .statistics .sideSheet .contentPanel .group .row,
  body .GeoGebraFrame .statistics .sideSheet .contentPanel .frequencyTable,
  body .GeoGebraFrame .statistics .sideSheet .contentPanel .frequencyTable td,
  body .GeoGebraFrame .gridCardPanel .gridCard .cardImagePanel {
    border-color: var(--lotus-border) !important;
  }
  body .GeoGebraFrame .expandableList .header .headerArrow svg,
  body .GeoGebraFrame .dropDown .arrow svg,
  body .GeoGebraFrame .comboBox .arrow svg {
    fill: var(--lotus-muted) !important;
  }
  body .GeoGebraFrame .checkbox .background {
    border-color: var(--lotus-muted) !important;
  }
  body .GeoGebraFrame .checkbox .hoverBg,
  body .GeoGebraFrame .radioButton .radioBg {
    background-color: transparent !important;
  }
  body .GeoGebraFrame .radioButton .radioBg .outerCircle {
    border-color: var(--lotus-muted) !important;
  }
  body .GeoGebraFrame .switch.off .track {
    background-color: var(--lotus-border) !important;
  }
  body .GeoGebraFrame .switch.off .thumb {
    background-color: var(--lotus-muted) !important;
  }
  .gwt-MenuBar .gwt-MenuItem,
  .dialogComponent .gwt-Label,
  .dialogComponent .gwt-CheckBox label {
    color: var(--lotus-text) !important;
  }
  .gwt-MenuBar .gwt-MenuItem-selected {
    background-color: var(--lotus-selection) !important;
    color: var(--lotus-text) !important;
  }
  /* Invert monochrome dark UI icons while preserving canvas and color pickers */
  body .GeoGebraFrame .toolbar img,
  body .GeoGebraFrame .toolbar svg,
  body .GeoGebraFrame .algebraPanel .arrowOutputImg,
  body .GeoGebraFrame .algebraPanel .flatButton img,
  body .GeoGebraFrame .algebraPanel .iconButton img,
  body .GeoGebraFrame .algebraPanel .more img,
  body .GeoGebraFrame .undoRedoPanel img,
  body .GeoGebraFrame .undoRedoPanel svg,
  body .GeoGebraFrame .StyleBarPanel img,
  body .GeoGebraFrame .StyleBarPanel svg,
  body .GeoGebraFrame .TitleBarPanel img,
  body .GeoGebraFrame .speedPanel img,
  body .GeoGebraFrame .keyboardPanel img,
  body .GeoGebraFrame .KeyBoard img,
  body .GeoGebraFrame .KeyBoard svg,
  body .GeoGebraFrame .matOpenKeyboardBtn img,
  body .GeoGebraFrame .closeTabbedKeyboardButton,
  body .GeoGebraFrame .closeTabbedKeyboardButton img,
  body .GeoGebraFrame .openResizeControlButton img,
  body .GeoGebraFrame .evControls img,
  body .GeoGebraFrame .headerView img,
  body .GeoGebraFrame .headerView .iconButton svg,
  body .GeoGebraFrame .headerView .flatButton svg,
  body .GeoGebraFrame .menuView .menuImg,
  body .GeoGebraFrame .tabPanel .buttonWithIcon img,
  body .GeoGebraFrame .floatingSideSheet .iconButton img,
  body .GeoGebraFrame .floatingSideSheet .flatButton img,
  body .GeoGebraFrame .dropDownPopup img,
  body .GeoGebraFrame .flatButton img,
  body .GeoGebraFrame .flatButton svg,
  body .GeoGebraFrame .iconButton img,
  body .GeoGebraFrame .iconButton svg,
  body .GeoGebraFrame .avNameLogo img {
    filter: invert(0.86) hue-rotate(180deg) brightness(1.05);
  }
  body .GeoGebraFrame .toolbar .toolbar_button[selected="true"] img,
  body .GeoGebraFrame .toolbar .toolbar_button.selected img {
    filter: invert(0.82) sepia(0.35) saturate(3) hue-rotate(215deg) brightness(1.08);
  }
  body .GeoGebraFrame .customScrollbar::-webkit-scrollbar,
  body .GeoGebraFrame ::-webkit-scrollbar,
  ::-webkit-scrollbar {
    width: 5px !important;
    height: 5px !important;
    background: transparent !important;
  }
  body .GeoGebraFrame .customScrollbar::-webkit-scrollbar-track,
  body .GeoGebraFrame ::-webkit-scrollbar-track,
  ::-webkit-scrollbar-track,
  ::-webkit-scrollbar-corner {
    background: var(--lotus-sidebar) !important;
  }
  body .GeoGebraFrame .customScrollbar::-webkit-scrollbar-thumb,
  body .GeoGebraFrame ::-webkit-scrollbar-thumb,
  ::-webkit-scrollbar-thumb {
    background: var(--lotus-border) !important;
    border-radius: 3px !important;
  }
  body .GeoGebraFrame .customScrollbar::-webkit-scrollbar-thumb:hover,
  body .GeoGebraFrame ::-webkit-scrollbar-thumb:hover,
  ::-webkit-scrollbar-thumb:hover {
    background: var(--lotus-muted) !important;
  }
</style>
)HTML"));
    html.append(QStringLiteral(R"HTML(<script src="geogebra-app://localhost/deployggb.js"></script>
</head>
<body>
<div id="ggb-loading">Loading GeoGebra…</div>
<div id="ggb-container"></div>
<script>
(function() {
  window.lotusApi = null;
  window.lotusReady = false;
  var pendingConfig = null;
  var suppressDirty = false;
  var dirtyTimer = null;

  function notify(tag, payload) {
    console.info(tag + ":" + JSON.stringify(payload || {}));
  }

  window.lotusOnMutate = function() {
    if (suppressDirty) return;
    if (dirtyTimer) clearTimeout(dirtyTimer);
    dirtyTimer = setTimeout(function() {
      notify("__LOTUS_GGB_DIRTY__", {});
    }, 120);
  };

  function bindListeners(api) {
    try {
      api.registerAddListener("lotusOnMutate");
      api.registerUpdateListener("lotusOnMutate");
      api.registerRemoveListener("lotusOnMutate");
      api.registerClearListener("lotusOnMutate");
    } catch (e) {}
  }

  function applyCommands(api, commands) {
    if (!commands || !commands.length) return;
    for (var i = 0; i < commands.length; i++) {
      var cmd = String(commands[i] || "").trim();
      if (cmd) api.evalCommand(cmd);
    }
  }

  function applyLotusTheme(api, hasSavedState) {
    if (!api || typeof api.setGraphicsOptions !== "function") return;
    var opts = {
      bgColor: "%1",
      axesColor: "%3",
      gridColor: "%9"
    };
    try {
      if (!hasSavedState) {
        api.setGraphicsOptions(1, opts);
        api.setGraphicsOptions(2, opts);
        api.setGraphicsOptions(-1, opts);
      } else {
        // Adapt default pure-white background in saved constructions to Lotus canvas
        var xml = typeof api.getXML === "function" ? api.getXML() : "";
        if (xml && xml.indexOf('<bgColor r="255" g="255" b="255"') !== -1) {
          api.setGraphicsOptions(1, opts);
          api.setGraphicsOptions(2, opts);
          api.setGraphicsOptions(-1, opts);
        }
      }
    } catch (e) {}
  }

  window.lotusInitApplet = function(config) {
    pendingConfig = config || {};
    var container = document.getElementById("ggb-container");
    container.innerHTML = "";
    window.lotusApi = null;
    window.lotusReady = false;
    var loading = document.getElementById("ggb-loading");
    if (loading) loading.style.display = "flex";

    var w = Math.max(200, container.clientWidth || window.innerWidth || 720);
    var h = Math.max(180, container.clientHeight || window.innerHeight || 420);

    var params = {
      id: "ggbApplet",
      appName: pendingConfig.appName || "graphing",
      width: w,
      height: h,
      showToolBar: true,
      showAlgebraInput: true,
      showMenuBar: false,
      enableRightClick: true,
      enableShiftDragZoom: true,
      enableLabelDrags: true,
      showResetIcon: false,
      showKeyboardOnFocus: false,
      allowStyleBar: true,
      useBrowserForJS: false,
      language: "en",
      appletOnLoad: function(api) {
        window.lotusApi = api;
        window.lotusReady = true;
        var themeStyle = document.getElementById("lotus-theme");
        if (themeStyle && document.head) {
          document.head.appendChild(themeStyle);
          if (!window._lotusThemeObserver) {
            window._lotusThemeObserver = new MutationObserver(function() {
              if (document.head && document.head.lastElementChild !== themeStyle) {
                document.head.appendChild(themeStyle);
              }
            });
            window._lotusThemeObserver.observe(document.head, { childList: true });
          }
        }
        var el = document.getElementById("ggb-loading");
        if (el) el.style.display = "none";
        suppressDirty = true;
        applyLotusTheme(api, !!(pendingConfig.stateBase64 || pendingConfig.materialId));
        if (!pendingConfig.stateBase64 && !pendingConfig.materialId && pendingConfig.commands) {
          applyCommands(api, pendingConfig.commands);
        }
        if (pendingConfig.showPanel === false) {
          window.lotusSetPanelVisible(false);
        }
        bindListeners(api);
        if (typeof api.closeKeyboard === "function") {
          try { api.closeKeyboard(); } catch (e) {}
        }
        setTimeout(function() {
          if (typeof api.closeKeyboard === "function") {
            try { api.closeKeyboard(); } catch (e) {}
          }
          var kbClose = document.querySelector(".closeTabbedKeyboardButton");
          if (kbClose) kbClose.click();
          suppressDirty = false;
        }, 500);
        notify("__LOTUS_GGB_READY__", {});
      }
    };
)HTML"));
    html.append(QStringLiteral(R"HTML(
    if (pendingConfig.stateBase64) {
      params.ggbBase64 = pendingConfig.stateBase64;
    } else if (pendingConfig.materialId) {
      params.material_id = pendingConfig.materialId;
    }

    var applet = new GGBApplet(params, true);
    if (pendingConfig.codebase) {
      applet.setHTML5Codebase(pendingConfig.codebase, true);
    }
    applet.inject("ggb-container");
  };

  window.lotusSetPanelVisible = function(visible) {
    if (!window.lotusApi) return;
    var prev = suppressDirty;
    suppressDirty = true;
    try {
      if (typeof window.lotusApi.showToolBar === "function") window.lotusApi.showToolBar(!!visible);
      if (typeof window.lotusApi.showAlgebraInput === "function") window.lotusApi.showAlgebraInput(!!visible);
    } catch (e) {}
    setTimeout(function() { suppressDirty = prev; }, 250);
  };

  window.lotusResize = function() {
    if (!window.lotusApi || typeof window.lotusApi.setSize !== "function") return;
    var w = Math.max(200, window.innerWidth || 720);
    var h = Math.max(180, window.innerHeight || 420);
    try {
      window.lotusApi.setSize(w, h);
    } catch (e) {}
  };

  window.lotusExportState = function(requestId) {
    if (!window.lotusApi) {
      notify("__LOTUS_GGB_EXPORT__", { requestId: requestId, error: "Applet not ready" });
      return;
    }
    var cmds = [];
    var objs = [];
    try {
      var api = window.lotusApi;
      var names = api.getAllObjectNames() || [];
      for (var i = 0; i < names.length; i++) {
        var name = String(names[i] || "").trim();
        if (!name) continue;
        try {
          if (typeof api.isAuxiliary === "function" && api.isAuxiliary(name)) continue;
        } catch (e) {}
        var type = "";
        var val = "";
        var def = "";
        var cmd = "";
        try { if (typeof api.getObjectType === "function") type = String(api.getObjectType(name) || "").trim(); } catch (e) {}
        try { val = String(api.getValueString(name) || "").trim(); } catch (e) {}
        try { def = String(api.getDefinitionString(name) || "").trim(); } catch (e) {}
        try { if (typeof api.getCommandString === "function") cmd = String(api.getCommandString(name) || "").trim(); } catch (e) {}

        var rawExpr = cmd || def;
        var line = "";
        if (rawExpr && /Integral|Derivative|\(/.test(rawExpr) && val.indexOf("(") === -1) {
          if (rawExpr.indexOf(name + " =") === 0 || rawExpr.indexOf(name + "=") === 0 || rawExpr.indexOf(name + ":") === 0) {
            line = rawExpr;
          } else {
            line = name + " = " + rawExpr;
          }
        } else if (val && val.indexOf("=") !== -1) {
          line = val;
        } else if (rawExpr) {
          line = (rawExpr.indexOf(name + " =") === 0 || rawExpr.indexOf(name + "=") === 0)
            ? rawExpr : (name + " = " + rawExpr);
        } else if (val) {
          line = val;
        }
        if (line) cmds.push(line);
        objs.push({
          name: name,
          type: type,
          definition: def,
          value: val,
          command: cmd
        });
      }
    } catch (e) {}

    var sent = false;
    function emitResult(b64) {
      if (sent) return;
      sent = true;
      notify("__LOTUS_GGB_EXPORT__", {
        requestId: requestId,
        base64: b64 || "",
        commands: cmds,
        objects: objs
      });
    }

    try {
      var immediate = window.lotusApi.getBase64(emitResult);
      if (typeof immediate === "string" && immediate.length > 0) {
        emitResult(immediate);
      }
    } catch (e) {
      emitResult("");
    }
  };

  window.addEventListener("resize", window.lotusResize);
})();
</script>
</body>
</html>
)HTML"));
    return html
        .arg(QLatin1String(WorkspaceTheme::canvas),
             QLatin1String(WorkspaceTheme::text),
             QLatin1String(WorkspaceTheme::muted),
             QLatin1String(WorkspaceTheme::accent),
             QLatin1String(WorkspaceTheme::raised),
             QLatin1String(WorkspaceTheme::selection),
             QLatin1String(WorkspaceTheme::sidebar),
             QLatin1String(WorkspaceTheme::rail),
             QLatin1String(WorkspaceTheme::border))
        .toUtf8();
}

QString resolveBundleFile(const QString &bundleRoot, const QString &requestPath) {
    QString clean = requestPath;
    while (clean.startsWith(u'/')) clean.remove(0, 1);
    if (clean.isEmpty()) return {};
    const QString normalized = QDir::cleanPath(clean);
    if (normalized.startsWith(QStringLiteral("..")) || QDir::isAbsolutePath(normalized)) return {};

    const QString direct = QDir(bundleRoot).filePath(normalized);
    if (QFileInfo::exists(direct) && QFileInfo(direct).isFile()) return direct;

    // Map /deployggb.js -> <root>/GeoGebra/deployggb.js if bundle extracted with GeoGebra/ wrapper.
    const QString nested = QDir(bundleRoot).filePath(QStringLiteral("GeoGebra/") + normalized);
    if (QFileInfo::exists(nested) && QFileInfo(nested).isFile()) return nested;

    return {};
}

QByteArray mimeTypeForPath(const QString &path) {
    if (path.endsWith(QStringLiteral(".js"), Qt::CaseInsensitive)) return QByteArrayLiteral("application/javascript");
    if (path.endsWith(QStringLiteral(".wasm"), Qt::CaseInsensitive)) return QByteArrayLiteral("application/wasm");
    if (path.endsWith(QStringLiteral(".css"), Qt::CaseInsensitive)) return QByteArrayLiteral("text/css");
    if (path.endsWith(QStringLiteral(".svg"), Qt::CaseInsensitive)) return QByteArrayLiteral("image/svg+xml");
    if (path.endsWith(QStringLiteral(".html"), Qt::CaseInsensitive)) return QByteArrayLiteral("text/html; charset=utf-8");
    if (path.endsWith(QStringLiteral(".json"), Qt::CaseInsensitive)) return QByteArrayLiteral("application/json");
    if (path.endsWith(QStringLiteral(".png"), Qt::CaseInsensitive)) return QByteArrayLiteral("image/png");
    if (path.endsWith(QStringLiteral(".gif"), Qt::CaseInsensitive)) return QByteArrayLiteral("image/gif");
    if (path.endsWith(QStringLiteral(".woff2"), Qt::CaseInsensitive)) return QByteArrayLiteral("font/woff2");
    if (path.endsWith(QStringLiteral(".woff"), Qt::CaseInsensitive)) return QByteArrayLiteral("font/woff");
    QMimeDatabase db;
    const auto mime = db.mimeTypeForFile(path);
    return mime.isValid() ? mime.name().toUtf8() : QByteArrayLiteral("application/octet-stream");
}

} // namespace

void registerGeoGebraUrlScheme() {
    QWebEngineUrlScheme scheme(QByteArrayLiteral("geogebra-app"));
    scheme.setSyntax(QWebEngineUrlScheme::Syntax::HostAndPort);
    scheme.setDefaultPort(80);
    scheme.setFlags(QWebEngineUrlScheme::SecureScheme
                    | QWebEngineUrlScheme::LocalAccessAllowed
                    | QWebEngineUrlScheme::CorsEnabled
                    | QWebEngineUrlScheme::FetchApiAllowed);
    QWebEngineUrlScheme::registerScheme(scheme);
}

QString findGeoGebraBundleRoot() {
    constexpr QStringView kGeoGebraAppBundleDir = u"geogebra";
    constexpr QStringView kDeployNestedPath = u"GeoGebra/deployggb.js";
    constexpr QStringView kDeployDirectPath = u"deployggb.js";

    QStringList candidates;
    const QString appBundleDir = QCoreApplication::instance()
        ? QDir(QCoreApplication::applicationDirPath()).filePath(kGeoGebraAppBundleDir.toString())
        : QString{};
    const QString dataDir = core::geoGebraDataDirectory();

    if (core::isPortableMode()) {
        if (!appBundleDir.isEmpty()) candidates.append(appBundleDir);
        if (!dataDir.isEmpty() && !candidates.contains(dataDir)) candidates.append(dataDir);
    } else {
        if (!dataDir.isEmpty()) candidates.append(dataDir);
        if (!appBundleDir.isEmpty() && !candidates.contains(appBundleDir)) candidates.append(appBundleDir);
    }

    for (const auto &dir : candidates) {
        if (QFileInfo::exists(QDir(dir).filePath(kDeployNestedPath.toString())) ||
            QFileInfo::exists(QDir(dir).filePath(kDeployDirectPath.toString()))) {
            return dir;
        }
    }
    return {};
}

bool isGeoGebraBundleAvailable() {
    return !findGeoGebraBundleRoot().isEmpty();
}

QWebEngineProfile *sharedGeoGebraProfile() {
    static QWebEngineProfile *profile = nullptr;
    if (!profile) {
        profile = new QWebEngineProfile();
        profile->setHttpCacheType(QWebEngineProfile::MemoryHttpCache);
        profile->setPersistentCookiesPolicy(QWebEngineProfile::NoPersistentCookies);
        auto *settings = profile->settings();
        settings->setAttribute(QWebEngineSettings::JavascriptEnabled, true);
        settings->setAttribute(QWebEngineSettings::LocalContentCanAccessRemoteUrls, true);
        settings->setAttribute(QWebEngineSettings::LocalContentCanAccessFileUrls, false);
        profile->installUrlSchemeHandler(QByteArrayLiteral("geogebra-app"), new GeoGebraUrlSchemeHandler(profile));
    }
    return profile;
}

GeoGebraUrlSchemeHandler::GeoGebraUrlSchemeHandler(QObject *parent) : QWebEngineUrlSchemeHandler(parent) {}

void GeoGebraUrlSchemeHandler::requestStarted(QWebEngineUrlRequestJob *job) {
    const auto url = job->requestUrl();
    const auto path = url.path();
    if (path == QStringLiteral("/applet.html")) {
        auto *buffer = new QBuffer(job);
        buffer->setData(appletHtmlBytes());
        buffer->open(QIODevice::ReadOnly);
        job->reply(QByteArrayLiteral("text/html; charset=utf-8"), buffer);
        return;
    }

    const auto root = findGeoGebraBundleRoot();
    if (root.isEmpty()) {
        job->fail(QWebEngineUrlRequestJob::UrlNotFound);
        return;
    }

    const auto filePath = resolveBundleFile(root, path);
    if (filePath.isEmpty()) {
        job->fail(QWebEngineUrlRequestJob::UrlNotFound);
        return;
    }

    auto *file = new QFile(filePath, job);
    if (!file->open(QIODevice::ReadOnly)) {
        job->fail(QWebEngineUrlRequestJob::RequestFailed);
        return;
    }
    job->reply(mimeTypeForPath(filePath), file);
}

} // namespace ui
