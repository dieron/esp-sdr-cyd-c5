plugins {
    id("com.android.application") version "8.7.3" apply false
    id("org.jetbrains.kotlin.android") version "2.0.21" apply false
    id("org.jetbrains.kotlin.plugin.compose") version "2.0.21" apply false
    id("com.google.devtools.ksp") version "2.0.21-1.0.28" apply false
}

// Optional: put the build output outside the source tree (useful when the
// source folder is synced by a cloud drive). Set espsdr.buildRoot in
// local.properties (git-ignored) or pass -Pespsdr.buildRoot=...; without it
// Gradle uses the usual <project>/build folders.
val localProps = java.util.Properties().apply {
    val f = rootDir.resolve("local.properties")
    if (f.isFile) f.inputStream().use { load(it) }
}
val buildRoot = providers.gradleProperty("espsdr.buildRoot").orNull
    ?: localProps.getProperty("espsdr.buildRoot")
if (!buildRoot.isNullOrBlank()) {
    allprojects {
        val sub = if (this == rootProject) "root" else name
        layout.buildDirectory.set(file("$buildRoot/$sub"))
    }
}
