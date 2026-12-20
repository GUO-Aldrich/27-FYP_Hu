plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "com.stm32.health"
    compileSdk = 35

    defaultConfig {
        applicationId = "com.stm32.health"
        minSdk = 23
        targetSdk = 35
        versionCode = 7
        versionName = "1.5"
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            proguardFiles(getDefaultProguardFile("proguard-android-optimize.txt"))
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_1_8
        targetCompatibility = JavaVersion.VERSION_1_8
    }

    kotlinOptions {
        jvmTarget = "1.8"
    }

    sourceSets {
        getByName("main") {
            assets.srcDirs(
                "src/main/assets",
                rootProject.file("../DebugWeb/webapp")
            )
        }
    }
}
