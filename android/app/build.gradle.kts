plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "com.issess.nbt.mirror"
    compileSdk = 34

    defaultConfig {
        applicationId = "com.issess.nbt.mirror"
        // 29: joining a Wi-Fi network for this app only (WifiNetworkSpecifier).
        minSdk = 29
        targetSdk = 34
        versionCode = 1
        versionName = "1.0"
    }

    buildTypes {
        release {
            isMinifyEnabled = false
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }

    lint {
        abortOnError = true
        warningsAsErrors = false
    }

    testOptions {
        unitTests.all { test ->
            // Lets the protocol tests talk to the real dongle daemon when it has been built.
            System.getenv("NBTMIRRORD_BIN")?.let { test.systemProperty("nbtmirrord.bin", it) }
            test.testLogging { events("passed", "skipped", "failed") }
        }
    }
}

dependencies {
    testImplementation("junit:junit:4.13.2")
}
