QT += core gui qml quick testlib concurrent network
CONFIG += c++20 testcase
# Tests build structs from just the fields a case is about.
QMAKE_CXXFLAGS += -Wno-missing-field-initializers
TARGET = editor_tests
TEMPLATE = app

INCLUDEPATH += ../src
LIBS += $$PWD/../third_party/tree-sitter-grammars/libgrammars.a -ltree-sitter

HEADERS += \
    ../src/editor/treesitter.h \
    ../src/editor/syntaxhighlighter.h \
    ../src/editor/editortext.h \
    ../src/editor/formatter.h \
    ../src/editor/markdownreader.h \
    ../src/editor/editordocument.h \
    ../src/editor/recovery.h \
    ../src/pathutil.h ../src/privatefiles.h \
    bwraptest.h ../src/allowedhosts.h ../src/sandboxnet.h \
    ../src/sandbox.h ../src/sandboxsessions.h ../src/codexsandbox.h ../src/agysandbox.h ../src/groksandbox.h \
    ../src/gitbranch.h \
    ../src/gitdiff.h \
    ../src/imagepreview.h \
    ../src/gitservice.h ../src/gitguard.h \
    ../src/gitwatch.h \
    ../src/searchcore.h \
    ../src/workspacebackend.h \
    ../src/reviewcomments.h

SOURCES += \
    editor_tests.cpp \
    ../src/editor/treesitter.cpp \
    ../src/editor/syntaxhighlighter.cpp \
    ../src/editor/editortext.cpp \
    ../src/editor/formatter.cpp \
    ../src/editor/markdownreader.cpp \
    ../src/editor/editordocument.cpp \
    ../src/editor/recovery.cpp \
    ../src/privatefiles.cpp ../src/allowedhosts.cpp \
    ../src/sandbox.cpp ../src/sandboxsessions.cpp ../src/codexsandbox.cpp ../src/agysandbox.cpp ../src/groksandbox.cpp \
    ../src/gitbranch.cpp \
    ../src/gitdiff.cpp \
    ../src/imagepreview.cpp \
    ../src/gitservice.cpp ../src/gitguard.cpp \
    ../src/gitwatch.cpp \
    ../src/searchcore.cpp \
    ../src/workspacebackend.cpp \
    ../src/reviewcomments.cpp

RESOURCES += editor_tests.qrc
