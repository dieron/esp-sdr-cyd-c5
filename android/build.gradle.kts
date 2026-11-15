plugins {
    id("com.android.application") version "8.7.3" apply false
    id("org.jetbrains.kotlin.android") version "2.0.21" apply false
    id("org.jetbrains.kotlin.plugin.compose") version "2.0.21" apply false
    id("com.google.devtools.ksp") version "2.0.21-1.0.28" apply false
}

// The project folder is synced by SynologyDrive: keep build output elsewhere.
// Set espsdr.buildRoot in gradle.properties (or -Pespsdr.buildRoot=...) to move
// it; without it Gradle uses the usual <project>/build folders.
val buildRoot = providers.gradleProperty("espsdr.buildRoot").orNull
if (!buildRoot.isNullOrBlank()) {
    allprojects {
        val sub = if (this == rootProject) "root" else name
        layout.buildDirectory.set(file("$buildRoot/$sub"))
    }
}
