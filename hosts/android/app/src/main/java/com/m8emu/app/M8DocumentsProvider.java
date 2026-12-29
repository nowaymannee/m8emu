package com.m8emu.app;

import android.content.Context;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.os.CancellationSignal;
import android.os.ParcelFileDescriptor;
import android.provider.DocumentsContract.Document;
import android.provider.DocumentsContract.Root;
import android.provider.DocumentsProvider;
import android.webkit.MimeTypeMap;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;

public class M8DocumentsProvider extends DocumentsProvider {
    private static final String ROOT_ID = "m8emu_root";
    private static final String ROOT_DOC_ID = "root";

    private static final String[] DEFAULT_ROOT_PROJECTION = new String[] {
        Root.COLUMN_ROOT_ID,
        Root.COLUMN_FLAGS,
        Root.COLUMN_ICON,
        Root.COLUMN_TITLE,
        Root.COLUMN_SUMMARY,
        Root.COLUMN_DOCUMENT_ID,
        Root.COLUMN_AVAILABLE_BYTES
    };

    private static final String[] DEFAULT_DOCUMENT_PROJECTION = new String[] {
        Document.COLUMN_DOCUMENT_ID,
        Document.COLUMN_MIME_TYPE,
        Document.COLUMN_DISPLAY_NAME,
        Document.COLUMN_LAST_MODIFIED,
        Document.COLUMN_FLAGS,
        Document.COLUMN_SIZE
    };

    @Override
    public boolean onCreate() {
        return true;
    }

    private File getRootDir() {
        Context context = getContext();
        if (context == null) {
            throw new IllegalStateException("Provider context is null");
        }
        return M8Activity.getStorageDir(context);
    }

    private static boolean isHiddenInternalFile(String name) {
        if (name.equals("card.img.lock")
                || name.equals("card.img.stamp")
                || name.equals("card.img.session")
                || name.startsWith("card.img.session.")) {
            return true;
        }
        return name.contains(".tmp");
    }

    private String getDocIdForFile(File root, File file) throws FileNotFoundException {
        try {
            String rootPath = root.getCanonicalPath();
            String filePath = file.getCanonicalPath();
            if (filePath.equals(rootPath)) {
                return ROOT_DOC_ID;
            }
            String prefix = rootPath.endsWith(File.separator) ? rootPath : rootPath + File.separator;
            if (!filePath.startsWith(prefix)) {
                throw new FileNotFoundException("Path outside m8emu storage");
            }
            return filePath.substring(prefix.length());
        } catch (IOException e) {
            throw new FileNotFoundException("Unable to resolve document path: " + e.getMessage());
        }
    }

    private File getFileForDocId(File root, String documentId) throws FileNotFoundException {
        if (ROOT_DOC_ID.equals(documentId)) {
            return root;
        }
        if (documentId == null || documentId.isEmpty() || documentId.startsWith(File.separator)) {
            throw new FileNotFoundException("Invalid document id: " + documentId);
        }
        try {
            String rootPath = root.getCanonicalPath();
            File target = new File(root, documentId);
            String targetPath = target.getCanonicalPath();
            String prefix = rootPath.endsWith(File.separator) ? rootPath : rootPath + File.separator;
            if (!targetPath.equals(rootPath) && !targetPath.startsWith(prefix)) {
                throw new FileNotFoundException("Document id escapes storage root");
            }
            return target;
        } catch (IOException e) {
            throw new FileNotFoundException("Unable to resolve document id: " + e.getMessage());
        }
    }

    private static String getMimeType(File file) {
        if (file.isDirectory()) {
            return Document.MIME_TYPE_DIR;
        }
        String name = file.getName();
        int dot = name.lastIndexOf('.');
        if (dot >= 0 && dot < name.length() - 1) {
            String ext = name.substring(dot + 1).toLowerCase();
            String mime = MimeTypeMap.getSingleton().getMimeTypeFromExtension(ext);
            if (mime != null) {
                return mime;
            }
        }
        return "application/octet-stream";
    }

    private void includeFile(MatrixCursor result, File root, File file) throws FileNotFoundException {
        String docId = getDocIdForFile(root, file);
        int flags = 0;
        if (file.isDirectory()) {
            if (file.canWrite()) {
                flags |= Document.FLAG_DIR_SUPPORTS_CREATE;
            }
        } else if (file.canWrite()) {
            flags |= Document.FLAG_SUPPORTS_WRITE;
        }
        if (!ROOT_DOC_ID.equals(docId) && file.getParentFile() != null && file.getParentFile().canWrite()) {
            flags |= Document.FLAG_SUPPORTS_DELETE | Document.FLAG_SUPPORTS_RENAME;
        }

        String displayName = ROOT_DOC_ID.equals(docId) ? "m8emu" : file.getName();
        MatrixCursor.RowBuilder row = result.newRow();
        row.add(Document.COLUMN_DOCUMENT_ID, docId);
        row.add(Document.COLUMN_MIME_TYPE, getMimeType(file));
        row.add(Document.COLUMN_DISPLAY_NAME, displayName);
        row.add(Document.COLUMN_LAST_MODIFIED, file.lastModified());
        row.add(Document.COLUMN_FLAGS, flags);
        row.add(Document.COLUMN_SIZE, file.isDirectory() ? 0L : file.length());
    }

    @Override
    public Cursor queryRoots(String[] projection) {
        File root = getRootDir();
        MatrixCursor result = new MatrixCursor(
            projection != null ? projection : DEFAULT_ROOT_PROJECTION);
        MatrixCursor.RowBuilder row = result.newRow();
        row.add(Root.COLUMN_ROOT_ID, ROOT_ID);
        row.add(Root.COLUMN_FLAGS,
            Root.FLAG_LOCAL_ONLY | Root.FLAG_SUPPORTS_CREATE | Root.FLAG_SUPPORTS_IS_CHILD);
        row.add(Root.COLUMN_ICON, R.mipmap.ic_launcher);
        row.add(Root.COLUMN_TITLE, "m8emu");
        row.add(Root.COLUMN_SUMMARY, "SD card (card.img) & firmware");
        row.add(Root.COLUMN_DOCUMENT_ID, ROOT_DOC_ID);
        row.add(Root.COLUMN_AVAILABLE_BYTES, root.getUsableSpace());
        return result;
    }

    @Override
    public Cursor queryDocument(String documentId, String[] projection) throws FileNotFoundException {
        File root = getRootDir();
        File file = getFileForDocId(root, documentId);
        if (!file.exists()) {
            throw new FileNotFoundException("Missing document: " + documentId);
        }
        MatrixCursor result = new MatrixCursor(
            projection != null ? projection : DEFAULT_DOCUMENT_PROJECTION);
        includeFile(result, root, file);
        return result;
    }

    @Override
    public Cursor queryChildDocuments(String parentDocumentId, String[] projection, String sortOrder)
            throws FileNotFoundException {
        File root = getRootDir();
        File parent = getFileForDocId(root, parentDocumentId);
        if (!parent.isDirectory()) {
            throw new FileNotFoundException("Not a directory: " + parentDocumentId);
        }
        MatrixCursor result = new MatrixCursor(
            projection != null ? projection : DEFAULT_DOCUMENT_PROJECTION);
        File[] children = parent.listFiles();
        if (children != null) {
            for (File child : children) {
                if (isHiddenInternalFile(child.getName())) {
                    continue;
                }
                includeFile(result, root, child);
            }
        }
        return result;
    }

    @Override
    public boolean isChildDocument(String parentDocumentId, String documentId) {
        try {
            File root = getRootDir();
            File parent = getFileForDocId(root, parentDocumentId);
            File child = getFileForDocId(root, documentId);
            String parentPath = parent.getCanonicalPath();
            String childPath = child.getCanonicalPath();
            String prefix = parentPath.endsWith(File.separator) ? parentPath : parentPath + File.separator;
            return childPath.startsWith(prefix);
        } catch (IOException e) {
            return false;
        }
    }

    @Override
    public ParcelFileDescriptor openDocument(String documentId, String mode, CancellationSignal signal)
            throws FileNotFoundException {
        File root = getRootDir();
        File file = getFileForDocId(root, documentId);
        int accessMode = ParcelFileDescriptor.parseMode(mode);
        if (mode != null && mode.contains("w") && "card.img".equals(file.getName())
                && root.equals(file.getParentFile())) {
            M8Activity.clearSessionFiles(root);
        }
        return ParcelFileDescriptor.open(file, accessMode);
    }

    @Override
    public String createDocument(String parentDocumentId, String mimeType, String displayName)
            throws FileNotFoundException {
        if (displayName == null || displayName.isEmpty()
                || displayName.contains("/") || displayName.contains("\\")
                || ".".equals(displayName) || "..".equals(displayName)) {
            throw new FileNotFoundException("Invalid display name: " + displayName);
        }
        File root = getRootDir();
        File parent = getFileForDocId(root, parentDocumentId);
        File target = new File(parent, displayName);
        if (Document.MIME_TYPE_DIR.equals(mimeType)) {
            if (!target.mkdir()) {
                throw new FileNotFoundException("Failed to create directory: " + displayName);
            }
        } else {
            try {
                if (!target.createNewFile()) {
                    throw new FileNotFoundException("File already exists: " + displayName);
                }
            } catch (IOException e) {
                throw new FileNotFoundException("Failed to create file: " + e.getMessage());
            }
        }
        return getDocIdForFile(root, target);
    }

    @Override
    public void deleteDocument(String documentId) throws FileNotFoundException {
        if (ROOT_DOC_ID.equals(documentId)) {
            throw new FileNotFoundException("Cannot delete root directory");
        }
        File root = getRootDir();
        File target = getFileForDocId(root, documentId);
        boolean isRootCard = "card.img".equals(target.getName()) && root.equals(target.getParentFile());
        if (!target.delete()) {
            throw new FileNotFoundException("Failed to delete: " + documentId);
        }
        if (isRootCard) {
            M8Activity.clearSessionFiles(root);
        }
    }

    @Override
    public String renameDocument(String documentId, String displayName) throws FileNotFoundException {
        if (ROOT_DOC_ID.equals(documentId) || displayName == null || displayName.isEmpty()
                || displayName.contains("/") || displayName.contains("\\")
                || ".".equals(displayName) || "..".equals(displayName)) {
            throw new FileNotFoundException("Invalid rename target: " + displayName);
        }
        File root = getRootDir();
        File target = getFileForDocId(root, documentId);
        File parent = target.getParentFile();
        if (parent == null) {
            throw new FileNotFoundException("Cannot rename root");
        }
        File dest = new File(parent, displayName);
        if (dest.exists()) {
            throw new FileNotFoundException("Destination already exists: " + displayName);
        }
        if (!target.renameTo(dest)) {
            throw new FileNotFoundException("Failed to rename: " + documentId);
        }
        if (root.equals(parent) && ("card.img".equals(target.getName()) || "card.img".equals(dest.getName()))) {
            M8Activity.clearSessionFiles(root);
        }
        return getDocIdForFile(root, dest);
    }
}
